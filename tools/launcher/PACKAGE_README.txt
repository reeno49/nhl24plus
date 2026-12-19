NHL 24+ (nhl24plus v0.1.2-beta)
=============================
NHL 24+ is a Windows PC version of NHL 24 (PS4), running the game through a customized
shadPS4-based emulator, with its own launcher, roster patch and performance fixes.

Play NHL 24 (PS4) on Windows PC. Early beta: expect rough edges, and please report them.

No game files are included, and we can't help you find them.

Install
-------
1. Extract this whole zip into a new, empty folder you can write to (not Program Files; a short
   path without special characters is safest). The files sit at the top of the zip, so make the
   folder first. Do not run the launcher from inside the zip.
2. Start launcher.exe and click "Install game". Pick your own NHL 24 base game package
   (v1.00, CUSA37933 or CUSA37934). The game is extracted into game_files\ next to the launcher
   (about 40 GB free space needed).
   Already have the game extracted? Click "Use existing game files" instead and pick its eboot.bin.
   A game_files\ folder next to launcher.exe (with eboot.bin in it) is used automatically.
3. Optional: "Install roster + CBA patch" installs the updated roster, contracts and salary cap. It removes your Franchise saves (a backup is kept).
   Your current files are backed up first, and "Restore backup" puts them back. The roster is active
   from the very first launch; the game's tutorials and intros still run.
4. Press Play.

Options has the display, picture, volume, game (PS4 profile name) and performance settings.
Changes are saved automatically.
Tools has folder shortcuts, a diagnostics zip for bug reports, shader cache clearing, save
export/import and "Use existing game files" (point at an already extracted game).
If the game crashes, the launcher offers to save the diagnostics zip. In the zip, your Windows user
name and profile folder name are replaced with <user> in the text files. Crash dump files (.dmp)
can't be cleaned and may still contain them, so only send the zip to people you trust.

Known issues
------------
- The game still uses the original calendar and schedule.
- "Sign in required" and EA server popups appear because the game is offline. Press OK to continue.
- Some stutter in the first minutes while shaders compile.
- Stuck at the opening faceoff: turn Reduce stutter off in Options, then start the game again.
- After an update, the first start can sit on "Loading..." for several minutes. Let it finish.
- Some players occasionally wear black helmets instead of their team colour.
- Online play is not working.
- Windows may warn you because the download is unsigned. Check the zip against the published
  SHA-256.

Requirements: Windows 10 or 11 (64-bit), a GPU with Vulkan 1.3 and current drivers, 8 GB of RAM
(16 GB recommended), about 40 GB of free space.

Help and bug reports: join the Discord: https://discord.gg/qFMUzy2NVd

Credits: built on shadPS4 (https://github.com/shadps4-emu/shadPS4) and HajDEO's nhl24pc
(https://github.com/HajDEO/nhl24pc). Licensed under the GPL (see LICENSE).

NHL 24+ is an unofficial fan project, not affiliated with or endorsed by EA or the NHL.

If something goes wrong: send the newest .log file from user\log (RecompLauncher: Open logs folder).
It starts with a PC-info block and your Windows user name is replaced with <user>.
