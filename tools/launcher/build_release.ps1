# Builds the launcher and assembles dist\NHL24Plus.zip (+ SHA256). Run from anywhere.
# Ships: emulator, launcher, payload\roster (optional roster + full CBA patch), ship\user\patches (default replay-fix patch).
$ErrorActionPreference = 'Stop'
$here    = $PSScriptRoot
$root    = Split-Path $here -Parent
$release = Join-Path $root 'release'
$dist    = Join-Path $here 'dist'
$stage   = Join-Path $dist 'NHL24Plus'
$csc     = 'C:\Windows\Microsoft.NET\Framework64\v4.0.30319\csc.exe'

if (Get-Process -Name launcher -ErrorAction SilentlyContinue) { throw 'Close launcher.exe first.' }

Push-Location $here
& $csc /nologo /target:winexe /win32icon:NHL24Launcher.ico /resource:bg.jpg,bg.jpg /out:launcher.exe `
    /r:System.Windows.Forms.dll /r:System.Drawing.dll /r:System.Core.dll /r:System.Web.Extensions.dll /r:System.IO.Compression.dll /r:System.IO.Compression.FileSystem.dll /r:System.Management.dll NHL24Launcher.cs
if ($LASTEXITCODE -ne 0) { Pop-Location; throw 'Launcher build failed.' }
Pop-Location

if (Test-Path $stage) { Remove-Item $stage -Recurse -Force }
New-Item -ItemType Directory -Path $stage | Out-Null

Copy-Item (Join-Path $here 'launcher.exe') $stage
Copy-Item (Join-Path $here 'recomplauncher.json') $stage
foreach ($f in 'nhl24.exe','msvcp140.dll','msvcp140_atomic_wait.dll','vcruntime140.dll','vcruntime140_1.dll') {
    Copy-Item (Join-Path $release $f) $stage
}
Copy-Item (Join-Path $root 'LICENSE') $stage
Copy-Item (Join-Path $here 'PACKAGE_README.txt') (Join-Path $stage 'README.txt')
$build = (Get-Item (Join-Path $here 'launcher.exe')).LastWriteTime.ToString('yyyy.MM.dd.HHmm')
Add-Content (Join-Path $stage 'README.txt') ("`r`nBuild: " + $build)
$version = [regex]::Match((Get-Content (Join-Path $here 'NHL24Launcher.cs') -Raw), 'AppTitle = "([^"]+)"').Groups[1].Value
if (-not $version) { throw 'AppTitle not found in NHL24Launcher.cs.' }
"$version (build $build)" | Set-Content (Join-Path $stage 'VERSION.txt') -Encoding ascii
# nhl24.exe reads payload\roster for the NHL24+ edition; without all of it players only get Stock.
foreach ($f in 'DATA','INDEX','NAME','nhl24.xml','sce_sys\icon0.png','sce_sys\param.sfo') {
    if (-not (Test-Path (Join-Path $here "payload\roster\$f"))) { throw "payload\roster\$f is missing." }
}
Copy-Item (Join-Path $here 'payload') $stage -Recurse
Copy-Item (Join-Path $here 'ship\user') $stage -Recurse

# RecompLauncher name: NHL24Plus-v<version>-Windows-x64.zip (version = AppTitle, e.g. "nhl24plus v0.1.2-beta" -> 0.1.2-beta)
$ver = ([regex]::Match($version, 'v(\d[^\s]*)')).Groups[1].Value
if (-not $ver) { throw "No version number in AppTitle '$version'." }
$zipName = "NHL24Plus-v$ver-Windows-x64.zip"
$zip = Join-Path $dist $zipName
if (Test-Path $zip) { Remove-Item $zip }
# Never ship the player's settings: user\config.json would overwrite theirs on update.
$cfg = Join-Path $stage 'user\config.json'
if (Test-Path $cfg) { Remove-Item $cfg -Force }
# Built with .NET ZipArchive so entries use forward slashes (Compress-Archive writes backslashes).
Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem
$fs = [System.IO.File]::Open($zip, 'Create')
$za = New-Object System.IO.Compression.ZipArchive($fs, [System.IO.Compression.ZipArchiveMode]::Create)
$base = (Resolve-Path $stage).Path.TrimEnd('\') + '\'
[void]$za.CreateEntry('user/')   # empty user\ marker: emulator stays portable
foreach ($f in Get-ChildItem $stage -Recurse -File) {
    $rel = $f.FullName.Substring($base.Length).Replace('\', '/')
    [void][System.IO.Compression.ZipFileExtensions]::CreateEntryFromFile($za, $f.FullName, $rel, [System.IO.Compression.CompressionLevel]::Optimal)
}
$za.Dispose(); $fs.Dispose()
$hash = (Get-FileHash $zip -Algorithm SHA256).Hash
"$hash  $zipName" | Set-Content ($zip + '.sha256') -Encoding ascii
"{0}  ({1} MB)" -f $zip, [math]::Round((Get-Item $zip).Length / 1MB, 1)
"SHA256 $hash"
"Build $build"
