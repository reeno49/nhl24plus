# Builds the RecompLauncher release zip from a finished PGO build. Nothing leaves this PC unless you pass -Publish.
#   powershell -ExecutionPolicy Bypass -File tools\make_release.ps1 [-Exe path] [-Out folder] [-Publish]
# Needs: VERSION file at the repo root, release-notes.md (only for -Publish), python + jsonschema (schema check),
#        gh signed in (only for -Publish). Writes: <Out>\NHL24Plus-v<ver>-Windows-x64.zip + .sha256.
# Dev layout (not in the repo): DevRoot has release\ (nhl24.exe + VC runtime DLLs) and launcher\ (payload\roster, ship\user\patches).
param(
  [string]$Exe,
  [string]$DevRoot,
  [string]$Out,
  [switch]$Publish,
  [switch]$SkipScan,
  [switch]$TestOnly   # dry-run of the script with an exe from an older version; refuses -Publish
)
$ErrorActionPreference = 'Stop'
# Repo root: this file is tools\make_release.ps1 (repo) or launcher\make_release.ps1 (dev copy).
$repo = Split-Path $PSScriptRoot -Parent
if (-not (Test-Path (Join-Path $repo 'VERSION'))) { $repo = Join-Path $repo 'build_work\clean_wt' }
if (-not (Test-Path (Join-Path $repo 'VERSION'))) { throw 'VERSION file not found (repo root).' }
if (-not $DevRoot) { $DevRoot = (Resolve-Path (Join-Path $repo '..\..')).Path }
if (-not $Exe) { $Exe = Join-Path $DevRoot 'release\nhl24.exe' }
$assets = Join-Path $DevRoot 'launcher'
$dllDir = Split-Path $Exe -Parent
$ver = (Get-Content (Join-Path $repo 'VERSION') -Raw).Trim()
$zipName = "NHL24Plus-v$ver-Windows-x64.zip"
if (-not $Out) { $Out = Join-Path $DevRoot "build_work\release_out_$ver" }
$problems = @()
function Fail($m) { $script:problems += $m; Write-Host "FAIL  $m" -ForegroundColor Red }
function Ok($m) { Write-Host "ok    $m" }

# 1. version consistency
& powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $repo 'tools\set_version.ps1') | Out-Null
if ($LASTEXITCODE -ne 0) { throw 'Version places do not match VERSION. Run tools\set_version.ps1 -Apply, rebuild the emulator, retry.' }
Ok "version $ver consistent"

# 2. the exe must be the PGO release build for THIS version
if (-not (Test-Path $Exe)) { throw "Exe not found: $Exe" }
$exeName = Split-Path $Exe -Leaf
if ($exeName -match 'build_\d|_dev|\.bak|stage\d' -and $exeName -ne 'nhl24.exe') { Write-Host "note  exe file name is '$exeName'" }
if ($Exe -match 'build_1217_1856') { throw 'That is the dev build. Never ship it.' }
$bytes = [IO.File]::ReadAllBytes($Exe)
$text = [Text.Encoding]::GetEncoding(28591).GetString($bytes)
$bytes = $null
if ($TestOnly -and $Publish) { throw '-TestOnly can never be published.' }
if ($TestOnly) { Write-Host 'note  TEST ONLY: exe version not checked' }
else {
  # The whole version: 'v0.2.1-beta' must not accept 'v0.2.1-beta-dev'.
  $found = @([regex]::Matches($text, 'nhl24plus v[0-9][0-9A-Za-z.+-]*') | ForEach-Object { $_.Value } | Select-Object -Unique)
  if ($found.Count -ne 1 -or $found[0] -cne "nhl24plus v$ver") { throw "The exe says '$($found -join "', '")', not 'nhl24plus v$ver'. Copy src\common\port_version.h to the build source and do the PGO rebuild first." }
}
$text = $null
if (-not $TestOnly) { Ok "exe contains 'nhl24plus v$ver'" }

# 3. stage the files
$stage = Join-Path $Out 'stage'
if (Test-Path $stage) { Remove-Item $stage -Recurse -Force }
New-Item -ItemType Directory -Path $stage -Force | Out-Null
Copy-Item (Join-Path $repo 'recomplauncher.json') $stage
Copy-Item $Exe (Join-Path $stage 'nhl24.exe')
foreach ($d in 'msvcp140.dll','msvcp140_atomic_wait.dll','vcruntime140.dll','vcruntime140_1.dll') { Copy-Item (Join-Path $dllDir $d) $stage }
Copy-Item (Join-Path $repo 'LICENSE') $stage
Copy-Item (Join-Path $repo 'docs\PACKAGE_README.txt') (Join-Path $stage 'README.txt')
"NHL 24+ v$ver" | Set-Content (Join-Path $stage 'VERSION.txt') -Encoding ascii
# Rosters the NHL24+ edition loads: payload\roster (game 1.00) and payload\roster_160 (game 1.60) (nhl24.exe: src/core/edition.cpp Payload())
foreach ($f in 'DATA','INDEX','NAME','nhl24.xml','sce_sys\icon0.png','sce_sys\param.sfo') {
  if (-not (Test-Path (Join-Path $assets "payload\roster\$f"))) { throw "payload\roster\$f is missing in $assets" }
}
foreach ($f in 'DATA','INDEX','NAME','sce_sys\icon0.png','sce_sys\param.sfo') {
  if (-not (Test-Path (Join-Path $assets "payload\roster_160\$f"))) { throw "payload\roster_160\$f is missing in $assets" }
}
# Each roster file says which game version its player numbers are for (roster_project\scratch\v160\renumber160.py).
foreach ($r in @('roster', '1.00'), @('roster_160', '1.60')) {
  $head = [IO.File]::ReadAllBytes((Join-Path $assets "payload\$($r[0])\DATA"))[60..63]
  if ([Text.Encoding]::ASCII.GetString([byte[]]$head) -ne $r[1]) { throw "payload\$($r[0])\DATA is not the $($r[1]) roster" }
}
Copy-Item (Join-Path $assets 'payload') $stage -Recurse
# Stock-game default patch (replay-freeze fix): user\patches\nhl24.xml. The NHL24+ edition uses payload\roster\nhl24.xml.
New-Item -ItemType Directory -Path (Join-Path $stage 'user\patches') -Force | Out-Null
Copy-Item (Join-Path $assets 'ship\user\patches\nhl24.xml') (Join-Path $stage 'user\patches\nhl24.xml')
# never ship settings, saves, backups
foreach ($bad in 'user\config.json','user\nhlplus.json','user\home','user\home_nhl24plus','user\home_nhl24plus_160','user\users.json') { $p = Join-Path $stage $bad; if (Test-Path $p) { Remove-Item $p -Recurse -Force } }
Get-ChildItem $stage -Recurse -File | Where-Object { $_.Name -match '\.(bak|orig|scan)' } | ForEach-Object { Remove-Item $_.FullName -Force; Write-Host "note  removed $($_.Name)" }

# 4. zip (forward slashes, recomplauncher.json at the top)
$zip = Join-Path $Out $zipName
if (Test-Path $zip) { Remove-Item $zip }
Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem
$fs = [IO.File]::Open($zip, 'Create')
$za = New-Object IO.Compression.ZipArchive($fs, [IO.Compression.ZipArchiveMode]::Create)
$base = (Resolve-Path $stage).Path.TrimEnd('\') + '\'
[void]$za.CreateEntry('user/')
foreach ($f in Get-ChildItem $stage -Recurse -File) {
  $rel = $f.FullName.Substring($base.Length).Replace('\', '/')
  [void][IO.Compression.ZipFileExtensions]::CreateEntryFromFile($za, $f.FullName, $rel, [IO.Compression.CompressionLevel]::Optimal)
}
$za.Dispose(); $fs.Dispose()
$hash = (Get-FileHash $zip -Algorithm SHA256).Hash
"$hash  $zipName" | Set-Content ($zip + '.sha256') -Encoding ascii
Ok ("{0}  {1} MB  SHA256 {2}" -f $zipName, [math]::Round((Get-Item $zip).Length / 1MB, 1), $hash)

# 5. checks on the zip itself
$z = [IO.Compression.ZipFile]::OpenRead($zip)
$names = $z.Entries | ForEach-Object { $_.FullName }
$z.Dispose()
if ($names | Where-Object { $_ -match '\\' }) { Fail 'zip has backslashes in entry names' } else { Ok 'forward slashes only' }
if ($names -notcontains 'recomplauncher.json') { Fail 'recomplauncher.json is not at the top' } else { Ok 'recomplauncher.json at the top' }
if ($names | Where-Object { $_ -match '^user/(config\.json|home|nhlplus\.json)' }) { Fail 'user settings or saves in the zip' } else { Ok 'no user config or saves' }
if ($names | Where-Object { $_ -match '\.(bak|orig|scan)' }) { Fail 'backup files in the zip' } else { Ok 'no .bak/.orig files' }
# every path the json mentions must exist in the zip
$json = Get-Content (Join-Path $stage 'recomplauncher.json') -Raw | ConvertFrom-Json
$need = @()
foreach ($sec in 'start','prepare') { if ($json.$sec -and $json.$sec.program) { $need += $json.$sec.program[0] } }
foreach ($n in ($need | Select-Object -Unique)) { if ($names -contains $n) { Ok "json program $n is in the zip" } else { Fail "json program $n missing from the zip" } }
# anything else that looks like a file path in the json strings (relative, with an extension) and is not a user\ runtime file
$paths = [regex]::Matches((Get-Content (Join-Path $stage 'recomplauncher.json') -Raw), '"((?:payload|user/patches)[^"]*)"') | ForEach-Object { $_.Groups[1].Value }
foreach ($p in $paths) { if (-not ($names | Where-Object { $_ -eq $p -or $_.StartsWith($p.TrimEnd('/') + '/') })) { Fail "json path $p not in zip" } }
Write-Host "note  program paths and payload/patches paths checked; runtime-created user\ files are not expected in the zip"

# 6. schema
$schemaFile = Join-Path $Out 'schema.json'
try { Invoke-WebRequest 'https://recomplauncher.com/schema/recomplauncher.json' -OutFile $schemaFile -UseBasicParsing -TimeoutSec 30 } catch { Fail "could not download the schema: $($_.Exception.Message)" }
if (Test-Path $schemaFile) {
  $py = @'
import json,sys,jsonschema
s=json.load(open(sys.argv[1],encoding='utf-8')); d=json.load(open(sys.argv[2],encoding='utf-8'))
errs=list(jsonschema.Draft202012Validator(s).iter_errors(d))
for e in errs: print('SCHEMA',list(e.path),e.message)
sys.exit(1 if errs else 0)
'@
  $pyFile = Join-Path $Out 'validate.py'; $py | Set-Content $pyFile -Encoding utf8
  & python -I $pyFile $schemaFile (Join-Path $stage 'recomplauncher.json')
  if ($LASTEXITCODE -ne 0) { Fail 'recomplauncher.json is not valid against the schema' } else { Ok 'recomplauncher.json valid against the schema' }
}

# 7. Defender scan (report only)
if (-not $SkipScan) {
  $mp = 'C:\Program Files\Windows Defender\MpCmdRun.exe'
  if (Test-Path $mp) {
    & $mp -Scan -ScanType 3 -File $zip -DisableRemediation | Out-Host
    if ($LASTEXITCODE -eq 0) { Ok 'Defender: no threats found' } else { Fail "Defender scan exit code $LASTEXITCODE (read the output above)" }
  } else { Write-Host 'note  MpCmdRun.exe not found, scan skipped' }
}

# 8. publish (always a draft; a FULL release, because RecompLauncher ignores pre-releases)
if ($Publish) {
  if ($problems.Count) { throw 'Not publishing: checks failed.' }
  $notes = Join-Path $repo 'release-notes.md'
  if (-not (Test-Path $notes)) { throw 'release-notes.md missing.' }
  $tag = "v$ver"
  # gh writes 'release not found' to stderr, which would stop the script under 'Stop'.
  $ErrorActionPreference = 'Continue'
  & gh release view $tag --repo reeno49/nhl24plus 2>&1 | Out-Null
  $found = $LASTEXITCODE -eq 0
  $ErrorActionPreference = 'Stop'
  if ($found) { throw "Release $tag already exists. This script never changes an existing release or tag." }
  & gh release create $tag $zip ($zip + '.sha256') --repo reeno49/nhl24plus --draft --title "NHL 24+ $tag" --notes-file $notes
  if ($LASTEXITCODE -ne 0) { throw 'gh release create failed' }
  Write-Host "Draft release $tag created. Publish it by hand on GitHub after the full game check. Leave 'Set as a pre-release' off: RecompLauncher ignores pre-releases."
} else { Write-Host 'Dry run: nothing was sent anywhere (use -Publish for a draft release).' }

Write-Host "`n== Summary =="
Write-Host "Version : $ver"
Write-Host "Zip     : $zip"
Write-Host "SHA256  : $hash"
Write-Host ("Problems: " + $(if ($problems.Count) { $problems -join '; ' } else { 'none' }))
if ($problems.Count) { exit 1 }
