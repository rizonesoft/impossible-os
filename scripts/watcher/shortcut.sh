#!/usr/bin/env bash
# shortcut.sh: create the "Impossible OS - Watcher" and "Impossible OS - Stop watcher" desktop shortcuts (Windows
# Terminal -> WSL -> watcher.sh start, or stop --ask). Same shape and icon source as the run's shortcuts in scripts/run-desktop.sh.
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
icodir="$(wslpath -u "$appdata\\ImpossibleOS")"; plain='%SystemRoot%\System32\wsl.exe,0'; start_icon=$plain; stop_icon=$plain
svg="$ROOT/resources/brand/logo.svg"; tmp=$(mktemp -d)
if command -v rsvg-convert >/dev/null && mkdir -p "$icodir" && rsvg-convert -w 512 -h 512 "$svg" -o "$tmp/logo.png" \
   && python3 "$HERE/../campaign-icon.py" frames "$tmp/logo.png" "$tmp/logo.png" "$tmp/base.ico" \
   && python3 "$HERE/../campaign-icon.py" badge "$tmp/base.ico" watcher "$tmp/watcher.ico" \
   && python3 "$HERE/../campaign-icon.py" badge "$tmp/base.ico" watcher-stop "$tmp/stop.ico"; then
  # Windows caches a shortcut's icon by its path, so the icon is named for its content: a changed one shows.
  ico="impossible-os-watcher-$(sha256sum "$tmp/watcher.ico" | cut -c1-8).ico"
  stop_ico="impossible-os-watcher-stop-$(sha256sum "$tmp/stop.ico" | cut -c1-8).ico"
  rm -f "$icodir"/impossible-os-watcher*.ico && mv "$tmp/watcher.ico" "$icodir/$ico" && mv "$tmp/stop.ico" "$icodir/$stop_ico"
  start_icon="$appdata\\ImpossibleOS\\$ico,0"; stop_icon="$appdata\\ImpossibleOS\\$stop_ico,0"
else
  echo "icon could not be made (needs rsvg-convert): using the WSL icon" >&2
fi
rm -rf "$tmp"
shortcut() {   # NAME TIP ICON ARGS...
  local name=$1 tip=$2 icon=$3; shift 3
  # shellcheck disable=SC2016  # PowerShell source: its $env: names are PowerShell's
  SC_PATH="$desktop\\$name.lnk" SC_TARGET="$wt" SC_ICON="$icon" SC_TIP="$tip" \
  SC_ARGS="--title \"$name\" wsl.exe -d $distro --cd $ROOT -- bash -l scripts/watcher/watcher.sh $*" \
  WSLENV="SC_PATH/w:SC_TARGET/w:SC_ARGS/w:SC_TIP/w:SC_ICON/w" \
    powershell.exe -NoProfile -Command '
      $s = (New-Object -ComObject WScript.Shell).CreateShortcut($env:SC_PATH)
      $s.TargetPath = $env:SC_TARGET
      $s.Arguments = $env:SC_ARGS
      $s.Description = $env:SC_TIP
      $s.IconLocation = $env:SC_ICON
      $s.Save()' || { echo "could not create: $name" >&2; return 1; }
  echo "created: $desktop\\$name.lnk"
}
shortcut "Impossible OS - Watcher" "Start or attach the run watcher (steers the runner; detach: Ctrl-b d)" "$start_icon" start \
  && shortcut "Impossible OS - Stop watcher" "Stop the run watcher (asks first); the run keeps running" "$stop_icon" stop --ask
