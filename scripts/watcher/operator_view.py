#!/usr/bin/env python3
"""What the operator gets when they double-click an Impossible shortcut: one ALERT line for each that would fail them.

On 2026-12-19 the watcher reported the SDK's visual test page as working because the file was there in WSL. Windows could
not follow the link to it, and once repaired the page stopped refreshing for ten hours unseen. So Windows itself reads
every shortcut on the desktop here, opens the file it names and, for a page, each picture on it; a WSL shortcut's folder and
script are looked up where it starts them. Nothing is launched and no window opens.
"""
import datetime
import pathlib
import re
import subprocess
import sys

BASE = pathlib.Path(__file__).resolve().parents[3]
POWERSHELL = "/mnt/c/Windows/System32/WindowsPowerShell/v1.0/powershell.exe"
PAGE_H = 3                                              # a page that fails to refresh is named once it is this old
# One line each: link|<name>|<arguments>, bad|<name>|<path Windows cannot open>, built|<name>|<the page's own build time>.
READ = r"""
[Console]::OutputEncoding = [Text.Encoding]::UTF8
$shell = New-Object -ComObject WScript.Shell
function Opens($p) { if ([IO.Directory]::Exists($p)) { return $true }
  try { $f = [IO.File]::Open($p, 'Open', 'Read', 'ReadWrite'); $f.Dispose(); $true } catch { $false } }
foreach ($link in Get-ChildItem ([Environment]::GetFolderPath('Desktop')) -Filter 'Impossible*.lnk') {
  $s = $shell.CreateShortcut($link.FullName); $name = $link.BaseName; $target = $s.TargetPath
  "link|$name|$($s.Arguments)"
  $paths = @([regex]::Matches($s.Arguments, '\\\\wsl[^"'']+') | % { $_.Value })
  if ($target -notmatch '\\WindowsApps\\') { $paths += $target } elseif (-not (Test-Path -LiteralPath $target)) { "bad|$name|$target" }
  foreach ($p in $paths) { if (-not (Opens $p)) { "bad|$name|$p" } }
  if ($target -match '\.html?$' -and (Opens $target)) {
    $html = [IO.File]::ReadAllText($target); $dir = [IO.Path]::GetDirectoryName($target)
    foreach ($m in [regex]::Matches($html, '<img[^>]*?src=[''"]([^''"]+)')) {
      $p = [IO.Path]::Combine($dir, [Uri]::UnescapeDataString($m.Groups[1].Value).Replace('/', '\'))
      if (-not (Opens $p)) { "bad|$name|$p" } }
    if ($html -match 'Built:</strong>\s*<code>([^<]+)') { "built|$name|$($Matches[1])" } }
}
"""


def read_desktop():
    done = subprocess.run([POWERSHELL, "-NoProfile", "-NonInteractive", "-Command", "-"], input=READ + "\n", cwd="/mnt/c",
                          capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=45)
    if done.returncode or "link|" not in done.stdout:
        raise OSError(f"Windows listed no shortcuts (exit {done.returncode}): {done.stderr.strip()[:120]}")
    return done.stdout


def page_status():
    """The visual page updater's own one-line status."""
    done = subprocess.run([sys.executable, str(BASE / "SDK/tools/visual_page.py"), "status"], capture_output=True, text=True, timeout=45)
    return done.stdout + done.stderr


def alerts(listing, status, now):
    bad = {}
    for line in listing.splitlines():
        kind, _, rest = line.strip().partition("|")
        name, _, value = rest.partition("|")
        if kind == "bad":
            bad.setdefault(name, []).append(value)
        elif kind == "link":
            folder = re.search(r"--cd'? '?\"?(/[^\s'\"]+)", value)
            if folder and not pathlib.Path(folder[1]).is_dir():
                yield f"{name}: the folder it starts in is gone: {folder[1]}"
            elif folder:
                for script in re.findall(r"(?<![\w/.])(?:scripts|tools)/[\w./-]+\.(?:sh|py)", value):
                    if not (pathlib.Path(folder[1]) / script).is_file():
                        yield f"{name}: the script it starts is gone: {folder[1]}/{script}"
        elif kind == "built":
            age = (now - datetime.datetime.fromisoformat(value.replace("Z", "+00:00"))).total_seconds() / 3600
            if age > PAGE_H and "healthy=False" in status:
                why = re.search(r"last_error: (.*)", status)
                yield f"{name}: it opens, and has failed to refresh since {value}: {why[1][-90:] if why else 'no reason given'}"
    for name, paths in bad.items():
        yield f"{name}: Windows cannot open {len(paths)} file(s) of it, first {paths[0]}"


def main():
    try:
        found = list(alerts(read_desktop(), page_status(), datetime.datetime.now(datetime.timezone.utc)))
    except (OSError, ValueError, subprocess.SubprocessError) as exc:
        found = [f"not checked, so report nothing as working: {str(exc)[:160]}"]
    for line in found:
        print(f"ALERT shortcut {line}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
