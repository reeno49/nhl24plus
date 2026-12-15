param([switch]$Reset, [string]$Live = 'C:\Users\ryan\Games\NHL24Plus')
$ErrorActionPreference = 'Stop'
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$liveLauncher = Join-Path $Live 'launcher.exe'
if (Get-Process -Name launcher, nhl24 -ErrorAction SilentlyContinue | Where-Object { $_.Path -like "$Live*" }) { throw "Close the launcher/game in $Live first." }
$tmp = Join-Path $here 'build_release_tmp.ps1'
$dev = Join-Path $here 'launcher.exe'
(Get-Content (Join-Path $here 'build_release.ps1') -Raw).Replace('if (Get-Process -Name launcher -ErrorAction SilentlyContinue)', "if (Get-Process -Name launcher -ErrorAction SilentlyContinue | Where-Object { `$_.Path -eq '$dev' })") | Set-Content $tmp -Encoding utf8
try { & $tmp | Out-Null } finally { Remove-Item $tmp -ErrorAction SilentlyContinue }
$stage = Join-Path $here 'dist\NHL24Plus'
robocopy $stage $Live /E /XD game_files user launcher_backups /NFL /NDL /NJH /NJS | Out-Null
if ($LASTEXITCODE -ge 8) { throw "robocopy failed ($LASTEXITCODE)" }
if ($Reset) {
    Get-ChildItem (Join-Path $Live 'user\home') -Directory -ErrorAction SilentlyContinue | ForEach-Object { Remove-Item (Join-Path $_.FullName 'savedata\CUSA37933') -Recurse -Force -ErrorAction SilentlyContinue }
    Remove-Item (Join-Path $Live 'launcher_backups') -Recurse -Force -ErrorAction SilentlyContinue
    Remove-Item (Join-Path $Live 'roster_pending.txt') -Force -ErrorAction SilentlyContinue
    Remove-Item (Join-Path $Live 'user\patches\nhl24.xml') -Force -ErrorAction SilentlyContinue
    Copy-Item (Join-Path $here 'ship\user\patches\nhl24.xml') (Join-Path $Live 'user\patches\nhl24.xml') -Force
    Write-Host 'Reset: profile/roster saves, backups and pending marker cleared; replay-fix patch restored.'
}
Write-Host "Updated $Live from dev build."
