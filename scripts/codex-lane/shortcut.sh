#!/usr/bin/env bash
# shortcut.sh <N>: create the "Impossible OS Lane N Codex" desktop shortcut (Windows Terminal -> WSL ->
# codex-lane.sh N start). Same shape as the watcher's (scripts/watcher/shortcut.sh); its icon is the Impossible OS
# logo with the Codex badge and an "N" pill (operator, 2026-12-12).
set -uo pipefail
N=${1:?usage: shortcut.sh <lane number>}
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
   && python3 "$ci" badge "$tmp/base.ico" codex "$tmp/runner.ico" \
   && python3 "$ci" number "$tmp/runner.ico" codex "$N" "$tmp/lane.ico"; then
  # Windows caches a shortcut's icon by its path, so the icon is named for its content: a changed one shows.
  ico="impossible-os-lane-$N-codex-$(sha256sum "$tmp/lane.ico" | cut -c1-8).ico"
  rm -f "$icodir"/impossible-os-lane-"$N"-codex*.ico && mv "$tmp/lane.ico" "$icodir/$ico"
  icon="$appdata\\ImpossibleOS\\$ico,0"
else
  echo "icon could not be made (needs rsvg-convert): using the WSL icon" >&2
fi
rm -rf "$tmp"
# The shortcut starts the launcher from the lane's own worktree, made here at origin/main when it is missing, so it
# never waits for the run to pull a new launcher into the primary tree.
wt=$(cd "$ROOT/.." && pwd -P)/impossible-os-lane-$N-codex
if [ ! -e "$wt/.git" ]; then
  if ! { git -C "$ROOT" fetch -q origin main && git -C "$ROOT" worktree add -q --detach "$wt" origin/main; }; then
    echo "could not make the lane $N worktree: $wt" >&2; exit 1
  fi
fi
name="Impossible OS Lane $N Codex"
# shellcheck disable=SC2016  # PowerShell source: its $env: names are PowerShell's
SC_PATH="$desktop\\$name.lnk" SC_TARGET="$wt" SC_ICON="$icon" \
SC_TIP="Start or attach lane $N on Codex (detach: Ctrl-b d)" \
SC_ARGS="--title \"$name\" wsl.exe -d $distro --cd $wt -- bash -l scripts/codex-lane/codex-lane.sh $N start" \
WSLENV="SC_PATH/w:SC_TARGET/w:SC_ARGS/w:SC_TIP/w:SC_ICON/w" \
  powershell.exe -NoProfile -Command '
    $s = (New-Object -ComObject WScript.Shell).CreateShortcut($env:SC_PATH)
    $s.TargetPath = $env:SC_TARGET
    $s.Arguments = $env:SC_ARGS
    $s.Description = $env:SC_TIP
    $s.IconLocation = $env:SC_ICON
    $s.Save()' || { echo "could not create: $name" >&2; exit 1; }
echo "created: $desktop\\$name.lnk"
