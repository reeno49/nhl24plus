nhl24plus v0.1-beta
===================
1. Extract this whole zip to a folder you can write to (not Program Files; a short path without
   special characters is safest). Do not run the launcher from inside the zip.
2. Start launcher.exe. Click "Install game" and pick your NHL 24 BASE GAME package
   (v1.00, US CUSA37933 or EU CUSA37934). When asked, you can also add the 1.60 update package
   (verified on the US version only). The game is extracted into game_files\ next to the launcher
   (about 40 GB free space needed).
3. Optional: "Install roster + CBA patch" replaces your roster with the bundled one and installs the
   matching CBA salary patch (they go together). Your current files are backed up first and
   "Restore backup" puts them back. Without it you get the game's own roster and only the replay fix.
   It also sets up a default profile with the roster already active, so it works from the very first
   launch (you can install it before ever starting the game; the game's tutorials/intros still run).
   More options has a "PS4 profile name" field to change the in-game profile name.
4. Press Play.
5. Tools... has folder shortcuts, a diagnostics zip for bug reports, shader cache clearing,
   saves export/import and "Use existing game files" (point at an already extracted game).
   If the game crashes, the launcher offers to save the diagnostics zip. Only one launcher and one
   game can run at a time. Diagnostics can include your Windows user name and folder names, so
   don't post that zip publicly.

Known issues
------------
- The calendar starts in 2023.
- "Sign in required" and EA server popups appear because the game is offline. Press OK to continue.
- Some stutter in the first minutes while shaders compile. It settles down as you play.
- The first start after updating nhl24plus can sit on "Loading..." for several minutes while your
  saved shaders are rebuilt. Let it finish; later starts are normal.
- "Lock resolution" (on by default, smoother replays and intros) only works with game version 1.00.
  With the 1.60 update it does nothing.
- Windows may warn about the download because it is unsigned. Check the zip against the published
  SHA-256 before you run it.

Requirements: Windows 10/11 x64, a Vulkan 1.3 GPU with current drivers, 8 GB RAM (16 GB recommended).

Credits: built on shadPS4 and HajDEO's nhl24pc (https://github.com/HajDEO/nhl24pc).
Licensed under the GPL (see LICENSE). Source: see the project repository.
