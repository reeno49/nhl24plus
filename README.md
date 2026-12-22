# NHL 24+

![Version](https://img.shields.io/github/v/release/reeno49/nhl24plus?include_prereleases&label=version)

Play **NHL 24 (PS4) on a Windows PC**. NHL 24+ runs the game through a customized shadPS4-based emulator and installs through [RecompLauncher](https://recomplauncher.com).

**Early beta.** Expect rough edges, and please report them.

**No game files are included, and we can't help you find them.** You need your own copy of NHL 24.

## What you get

- Easy install from your own NHL 24 file (or a folder you already extracted)
- Two ways to play, one install: **Stock** (the game as it is) or **NHL24+** (updated rosters, contracts and salary cap). Each keeps its own saves.
- Smooth play: unlocked frame rate, shader cache, fixes for freezes in replays
- A simple Settings page in RecompLauncher
- Bug reports that are easy to send

## Requirements

- Windows 10 or 11 (64-bit)
- A graphics card with Vulkan 1.3 and current drivers
- 8 GB of RAM (16 GB recommended)
- About 40 GB of free space (46 GB with the 1.60 update)
- Your own NHL 24 base game, version 1.00 (CUSA37933 or CUSA37934)
- Version 1.60 update (optional): your own NHL 24 update 1.60 (CUSA37933). Both Stock and NHL24+ work with it. Needs about 6 GB more space.

## Install (with RecompLauncher)

1. Open RecompLauncher and find **NHL 24+**.
2. Click **Easy Setup**.
3. Pick your game: the base **.pkg** file, or a folder you already extracted. A .pkg is unpacked for you (this takes several minutes). A folder is used where it is, so don't move it later.
4. Optional: pick the **1.60 update** .pkg. See "Game version" below. Most people should leave this empty.
5. Press **Play**.

Don't see a dialog or a button? Update RecompLauncher first.

## Settings

Open the game's Settings in RecompLauncher. The main ones:

- **Rosters**: Stock (original rosters, the default) or NHL24+ (updated rosters)
- **Setup question**: "Start with updated rosters?" is asked once when you set up. Off = Stock. It only sets the starting choice: setting up again with the same answer never changes what you picked in Settings.
- **Display mode**, **Window size**, **V-Sync**
- **Unlocked frame rate**: on by default. Turn off to cap framerate at 60 frames per second
- **Language**, **Volume**, **Confirm button** (X or Circle)
- **Shader cache**: on by default. Fewer stutters after the first runs.
- **Lock resolution in replays and intros**: on by default
- **Reduce stutter**: on by default. If the game sticks at the opening faceoff, turn it off.
- **Advanced** (collapsed): sharpening, FSR, graphics card, trophy popups, and more

The defaults are meant to work for most PCs. If you are unsure, leave them.

## Stock and NHL24+

- **Stock** is the original game.
- **NHL24+** adds the updated rosters, contracts and salary cap (Franchise starts with a 104M cap).
- Switch any time in Settings. Your saves for each edition are kept apart, and nothing is deleted.
- **First start of NHL24+** with a brand-new profile: the game must finish its first-time screens before it can load the roster. A box asks you to **Restart game** (recommended) or **I'll pick it myself**. Two nhl24.exe entries in Task Manager during that start are normal.

## Game version 1.00 and 1.60

- The game works on **1.00** (recommended). Set it up with no update.
- You can add the optional **1.60 update** .pkg in Easy Setup. **Stock** and **NHL24+** both work with it.
- NHL24+ keeps separate saves for 1.00 and 1.60, because the two versions number their players differently. A Franchise you start on one doesn't show up on the other, and it's still there when you go back.
- Roster changes you made in the game on 1.00 don't carry over to 1.60.
- Your saves are copied to `user\save_backups` before the version changes.
- To go back to 1.00: in RecompLauncher use Set Up Again and tick **Remove the 1.60 update**. Nothing is deleted (the update folder is renamed to `game_files-UPDATE.off`), and your saves are kept.
- To add 1.60 again after that: turn the **Remove the 1.60 update** tick off first. RecompLauncher keeps it on, and while it is on the update file is ignored.
- The 1.60 update counts as experimental.

## Saves and backups

- Saves live in `user\home` (Stock), `user\home_nhl24plus` (NHL24+) and `user\home_nhl24plus_160` (NHL24+ on game version 1.60) inside the install folder.
- RecompLauncher's save backups and cloud saves cover all of them. Restoring a backup brings **all** editions back to that moment.
- Before a new Franchise in NHL24+, you can delete old Franchise saves if the game acts strangely.

## Known issues

- The game still uses the original calendar and schedule.
- "Sign in required" and EA server popups appear because the game is offline. Press OK.
- Some stutter in the first minutes while shaders compile.
- **Stuck at the opening faceoff:** turn **Reduce stutter** off and start again.
- On game version 1.60, NHL24+ is new and less tested than on 1.00, above all later Franchise seasons.
- Some players occasionally wear black helmets instead of their team colour.
- Online play is not working.
- Windows may warn you because the download is unsigned. Compare the zip with the published SHA-256.

## Help and bug reports

1. In RecompLauncher, press **Open logs folder**.
2. Send the **newest `.log` file** (it is called `shad_log.log`). It starts with a short block about your PC. Your Windows user name is hidden automatically as `<user>`.
3. Say what you were doing when it went wrong.

Join the Discord: https://discord.gg/qFMUzy2NVd

## Building from source

You need Windows 10/11 x64 with Visual Studio or Build Tools ("Desktop development with C++"), LLVM (clang-cl), CMake, Ninja and Python 3.

1. Clone with submodules: `git clone --recursive https://github.com/reeno49/nhl24plus`
2. From the repository folder:
   `powershell -NoProfile -ExecutionPolicy Bypass -File tools\build_nhlport.ps1`
   This builds `build\nhl24.exe`.
3. The roster packs (`payload\roster` and `payload\roster_160`) are not in the repository, so a source build only offers Stock.

The version number lives in one file, `VERSION`. Run `tools\set_version.ps1 -Apply` after changing it.


## Credits

NHL 24+ is built on [shadPS4](https://github.com/shadps4-emu/shadPS4) and [HajDEO's nhl24pc](https://github.com/HajDEO/nhl24pc).

## License

GPL. See [LICENSE](LICENSE).

*NHL 24+ is an unofficial fan project, not affiliated with or endorsed by EA or the NHL.*
