# NHL 24+

NHL 24+ is a Windows PC version of NHL 24 (PS4), running the game through a customized shadPS4-based emulator, with its own launcher, roster patch and performance fixes.

Play NHL 24 (PS4) on Windows PC, using a custom launcher and optional roster + CBA patches.

**Early beta (v0.1).** Expect rough edges, and please report them.

## Features

- Installs the game from your own package files
- Updated roster, contracts and salary cap, with backup and restore
- Resolution lock for smoother replays and intros
- Display options, save export and import, and a diagnostics zip for bug reports

## Requirements

- Windows 10 or 11 (64-bit)
- A GPU with Vulkan 1.3 and current drivers
- 8 GB of RAM (16 GB recommended)
- About 40 GB of free space
- Your own NHL 24 base game package (v1.00, CUSA37933 or CUSA37934). Our patches don't support 1.60 yet, so don't worry about those.

**No game files are included, and we can't help you find them.**

## Install

1. Download `NHL24Plus.zip` from [Releases](../../releases).
2. Extract the whole zip into a new, empty folder you can write to (not Program Files).
3. Run `launcher.exe` and click **Install game**. Already have the game extracted? Click **Use existing game files** instead and pick its `eboot.bin`. A `game_files` folder next to `launcher.exe` is used automatically.
4. Optional: click **Install roster + CBA patch**.
5. Press **Play**.

## Known issues

- The game still uses the original calendar and schedule.
- "Sign in required" and EA server popups appear because the game is offline.
- Some stutter in the first minutes while shaders compile.
- Stuck at the opening faceoff: turn **Reduce stutter** off in Options, then start the game again.
- After an update, the first start can sit on "Loading..." for several minutes. Let it finish.
- Some players occasionally wear black helmets instead of their team colour.
- Online play is not working.
- Windows may warn you because the download is unsigned. Check the zip against the published SHA-256.

## Help and bug reports

Join the Discord: https://discord.gg/qFMUzy2NVd

In the diagnostics zip, your Windows user name and profile folder name are replaced with `<user>` in the text files. Crash dump files (`.dmp`) can't be cleaned and may still contain them, so only send the zip to people you trust.

## Building from source

You need Windows 10/11 x64 with:

- Visual Studio 2022 or Build Tools 2022 with "Desktop development with C++"
- LLVM (clang-cl), CMake, Ninja and Python 3

1. Clone with submodules: `git clone --recursive <this repository>`
2. In PowerShell, from the repository folder:
   `powershell -NoProfile -ExecutionPolicy Bypass -File tools\build_nhlport.ps1`
   This builds `build\nhl24.exe`.
3. Launcher: from `tools\launcher`, run
   `C:\Windows\Microsoft.NET\Framework64\v4.0.30319\csc.exe /nologo /target:winexe /win32icon:NHL24Launcher.ico /resource:bg.jpg,bg.jpg /out:launcher.exe /r:System.Windows.Forms.dll /r:System.Drawing.dll /r:System.Core.dll /r:System.Web.Extensions.dll /r:System.IO.Compression.dll /r:System.IO.Compression.FileSystem.dll NHL24Launcher.cs`
4. Put `launcher.exe` next to `nhl24.exe` and the runtime DLLs (`msvcp140.dll`, `msvcp140_atomic_wait.dll`, `vcruntime140.dll`, `vcruntime140_1.dll`).

The roster pack (`payload\`) is not in the repository, so a source build has no **Install roster + CBA patch**.

## Credits

NHL 24+ is built on [shadPS4](https://github.com/shadps4-emu/shadPS4) and [HajDEO's nhl24pc](https://github.com/HajDEO/nhl24pc).

## License

GPL. See [LICENSE](LICENSE).

*NHL 24+ is an unofficial fan project, not affiliated with or endorsed by EA or the NHL.*
