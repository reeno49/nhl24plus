# GitHub page (proposed, nothing applied yet)

**Description:** Play NHL 24 (PS4) on Windows PC. Installs through RecompLauncher. Early beta.

**Topics:** nhl, nhl24, ps4, shadps4, emulator, windows, recomplauncher, hockey

**Homepage:** blank (or the RecompLauncher page once it exists)

**Old releases (v0.1-beta, v0.1.1-beta):** keep them. Add this line at the top of each release description:
> Legacy build with its own launcher (launcher.exe). New installs should use NHL 24+ v0.2.0-beta or later through RecompLauncher.

**New release** (`<ver>` is what the `VERSION` file says): title `NHL 24+ v<ver>`, tag `v<ver>`, notes from `release-notes.md`, assets `NHL24Plus-v<ver>-Windows-x64.zip` and `.sha256`. `tools\make_release.ps1 -Publish` makes it as a draft. Publish it by hand as a **full release**, never as a pre-release: RecompLauncher ignores pre-releases, so players would not get it.

Commands to apply later (run by the coordinator after Ryan agrees):
```
gh repo edit reeno49/nhl24plus --description "Play NHL 24 (PS4) on Windows PC. Installs through RecompLauncher. Early beta." --add-topic nhl,nhl24,ps4,shadps4,emulator,windows,recomplauncher,hockey
```
