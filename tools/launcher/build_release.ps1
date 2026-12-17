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
Copy-Item (Join-Path $here 'payload') $stage -Recurse
Copy-Item (Join-Path $here 'ship\user') $stage -Recurse

$zip = Join-Path $dist 'NHL24Plus.zip'
if (Test-Path $zip) { Remove-Item $zip }
# Zip the stage's contents (no wrapper folder): launcher.exe and recomplauncher.json sit at the top.
Compress-Archive -Path (Join-Path $stage '*') -DestinationPath $zip
$hash = (Get-FileHash $zip -Algorithm SHA256).Hash
"$hash  NHL24Plus.zip" | Set-Content (Join-Path $dist 'NHL24Plus.zip.sha256') -Encoding ascii
"{0}  ({1} MB)" -f $zip, [math]::Round((Get-Item $zip).Length / 1MB, 1)
"SHA256 $hash"
"Build $build"
