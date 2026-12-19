> **Legacy.** This is the old custom launcher, used only by the v0.1 builds. NHL 24+ v0.2.0-beta and later install through RecompLauncher (see the repo README). Kept for reference.

# NHL 24+ launcher

WinForms launcher/installer for the NHL 24 port. Single C# file, built with the .NET Framework compiler
(`C:\Windows\Microsoft.NET\Framework64\v4.0.30319\csc.exe`).

Not included here (add them next to the source to build):
- `payload\` (bundled roster and CBA patch) and `ship\user\patches\nhl24.xml`

`build_release.ps1` expects the original dev layout: the launcher folder sits next to `release\` (built
`nhl24.exe` + runtime DLLs) and the repo `LICENSE`. It produces `dist\NHL24Plus.zip`.

Version: it lives in `AppTitle` in `NHL24Launcher.cs` plus line 1 of `PACKAGE_README.txt`. Bump both for each release;
`build_release.ps1` reads `AppTitle` for `VERSION.txt`.
