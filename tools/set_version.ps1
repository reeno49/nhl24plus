# One place for the version: the VERSION file at the repo root.
#   set_version.ps1          -> checks that every place matches VERSION (exit 1 if not)
#   set_version.ps1 -Apply   -> rewrites the places from VERSION
# Places: src/common/port_version.h, tools/launcher/NHL24Launcher.cs (AppTitle, legacy),
#         tools/launcher/PACKAGE_README.txt line 1 (legacy). Dev copy in launcher\ is also handled if -Extra is given.
param([switch]$Apply, [string[]]$Extra = @())
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$ver = (Get-Content (Join-Path $root 'VERSION') -Raw).Trim()
if ($ver -notmatch '^\d+\.\d+\.\d+(-[0-9A-Za-z.]+)?$') { throw "VERSION '$ver' is not like 0.2.0-beta" }
$title = "nhl24plus v$ver"
$targets = @(
  @{ f = Join-Path $root 'src/common/port_version.h'; re = '(?<=#define NHL24PLUS_TITLE ")[^"]*'; val = $title },
  @{ f = Join-Path $root 'tools/launcher/NHL24Launcher.cs'; re = '(?<=AppTitle = ")[^"]*'; val = $title },
  @{ f = Join-Path $root 'tools/launcher/PACKAGE_README.txt'; re = '(?<=^NHL 24\+ \()[^)]*'; val = $title; opt = $true }
)
foreach ($e in $Extra) {
  $targets += @{ f = Join-Path $e 'NHL24Launcher.cs'; re = '(?<=AppTitle = ")[^"]*'; val = $title }
  $targets += @{ f = Join-Path $e 'PACKAGE_README.txt'; re = '(?<=^NHL 24\+ \()[^)]*'; val = $title }
}
$bad = 0
foreach ($t in $targets) {
  if (-not (Test-Path $t.f)) { if ($t.opt) { continue } ; Write-Host "MISSING $($t.f)"; $bad++; continue }
  $txt = [IO.File]::ReadAllText($t.f)
  $m = [regex]::Match($txt, $t.re, 'Multiline')
  if (-not $m.Success) { Write-Host "NO VERSION FOUND in $($t.f)"; $bad++; continue }
  if ($m.Value -eq $t.val) { Write-Host "ok   $($t.f)"; continue }
  if ($Apply) {
    $new = $txt.Remove($m.Index, $m.Length).Insert($m.Index, $t.val)
    [IO.File]::WriteAllText($t.f, $new, (New-Object Text.UTF8Encoding($false)))
    Write-Host "set  $($t.f)  ($($m.Value) -> $($t.val))"
  } else { Write-Host "DIFF $($t.f): '$($m.Value)' should be '$($t.val)'"; $bad++ }
}
if ($bad) { exit 1 }
Write-Host "Version $ver is consistent."
