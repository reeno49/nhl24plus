# One place for the version: the VERSION file at the repo root.
#   set_version.ps1          -> checks that every place matches VERSION (exit 1 if not)
#   set_version.ps1 -Apply   -> rewrites the places from VERSION
# Place: src/common/port_version.h.
param([switch]$Apply)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$ver = (Get-Content (Join-Path $root 'VERSION') -Raw).Trim()
if ($ver -notmatch '^\d+\.\d+\.\d+(-[0-9A-Za-z.]+)?$') { throw "VERSION '$ver' is not like 0.2.0-beta" }
$title = "nhl24plus v$ver"
$targets = @(
  @{ f = Join-Path $root 'src/common/port_version.h'; re = '(?<=#define NHL24PLUS_TITLE ")[^"]*'; val = $title }
)
$bad = 0
foreach ($t in $targets) {
  if (-not (Test-Path $t.f)) { Write-Host "MISSING $($t.f)"; $bad++; continue }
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
