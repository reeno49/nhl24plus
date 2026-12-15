# NHL 24+ launcher

WinForms launcher/installer for the NHL 24 port. Single C# file, built with the .NET Framework compiler
(`C:\Windows\Microsoft.NET\Framework64\v4.0.30319\csc.exe`).

Not included here (add them next to the source to build):
- `bg.jpg` (launcher/splash background, embedded as a resource) and `NHL24Launcher.ico`
- `payload\` (bundled roster, CBA patch and default profile) and `ship\user\patches\nhl24.xml`

`build_release.ps1` expects the original dev layout: the launcher folder sits next to `release\` (built
`nhl24.exe` + runtime DLLs) and the repo `LICENSE`. It produces `dist\NHL24Plus.zip`.
`update_live_copy.ps1` copies the dev build into a test install (`-Reset` also clears roster saves).
