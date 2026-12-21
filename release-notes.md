**Early beta.** NHL 24+ now installs and runs through [RecompLauncher](https://recomplauncher.com). The old custom launcher is gone from this build.

## What is new
- Install from RecompLauncher with Easy Setup: pick your NHL 24 .pkg or an extracted folder
- Settings page in RecompLauncher (display, frame rate, language, volume, fixes)
- **Stock** and **NHL24+** (updated rosters) editions in one install, each with its own saves. Setup asks "Start with updated rosters?" (off = Stock). Switch any time in Settings.
- Optional 1.60 update (Stock only for now). Saves are copied before the version changes.
- Easier bug reports: send the newest `.log` from "Open logs folder". Your Windows user name is hidden.
- Fix for the freeze in replays, also on 1.60

## Known issues
- Stuck at the opening faceoff: turn **Reduce stutter** off
- Some players occasionally wear black helmets instead of their team colour
- Some stutter in the first minutes while shaders compile
- NHL24+ roster and salary cap don't work with 1.60 yet
- The 1.60 update is experimental. There is no undo button yet: to go back to 1.00, close the game and rename the folder `game_files-UPDATE` to `game_files-UPDATE.off` in the install folder
- First start of NHL24+ with a new profile asks for a restart
- Online play is not working; Windows may warn about the unsigned download

You need your own copy of NHL 24 (base game 1.00). No game files are included.
Compare the zip with the `.sha256` file if you like.
