# Changelog

What changed for players in each version. Newest first.

## 0.3.0-beta (not released yet)

### New
- NHL24+ (updated rosters and salary cap) now works with the 1.60 update. The game picks the right roster for your version by itself.
- On 1.60, NHL24+ keeps its own saves, separate from 1.00.
- If you already play 1.60 with NHL24+ picked, you got the original rosters until now. Those saves are still there: set Rosters to Stock to play them.
- Saved shaders now load faster when the game starts. How much depends on your PC. Your old saved shaders are moved into one file the first time you start.
- Busy scenes need less work from your processor, so they can run smoother. How much depends on your PC.

## 0.2.2-beta (2026-12-23)

### Fixed
- Fixed graphics mistakes that are a likely cause of long freezes and the "Device lost" crash during games.
- Changing the size of the game window no longer risks freezing or crashing the game.
- Sticks and triggers react a little sooner: the game no longer smooths a real controller as if it were a keyboard.
- Two players on one PC: the second player's triggers should no longer stop working partway through a game.
- Creation Zone no longer crashes in NHL24+ when you open Create Player. You still can't add your own skaters or goalies there: the updated rosters already use up the game's limit for created players. Set Rosters to Stock to create players. If you changed the roster in the game, you keep your own copy and this fix doesn't reach it.
- A new Franchise in NHL24+ now gets the updated draft picks (it used to get the original ones). Franchises already started keep theirs.
- Cleaned up some damaged data inside the NHL24+ roster file. Players, teams and contracts are unchanged.

## 0.2.1-beta (2026-12-22)

### Fixed
- Linux (Wine/Proton): the game no longer gets stuck on "Checking" after the title screen.
- Setting up again keeps the 1.60 update, even if you deleted its .pkg. Only the new "Remove the 1.60 update?" tick takes it off.
- If the 1.60 update can't be removed or added, your setup stays usable and you can simply try again.

### New
- "Remove the 1.60 update?" tick in setup, to go back to game version 1.00. Nothing is deleted. The tick stays on: turn it off before you add 1.60 again. Setup tells you if you forget.
- The window title shows which version you are running.
- Logs are more useful for bug reports: they note Wine/Proton, when saves open and close, and freezes in the last run.
- Logs hide more personal details: email addresses, and your user name on Linux too.

### Changed
- Setup and settings texts are in plainer words.
- The Language list only shows languages NHL 24 has.
- Starting the game before setup now tells you to use RecompLauncher.
- The old custom launcher files are gone.

## 0.2.0-beta (2026-12-19)

### New
- Installs and runs through RecompLauncher, with Easy Setup and a settings page. This replaces the old custom launcher.
- Stock and NHL24+ (updated rosters) in one install, each with its own saves.
- Optional 1.60 update, with the original rosters only. Saves are copied before the game version changes.
- Easier bug reports: send the newest log from "Open logs folder". Your Windows user name is hidden.

### Fixed
- Freeze in replays, now also on game version 1.60.

## 0.1.1-beta (2026-12-17) and 0.1-beta (2026-12-15)
- First public versions, with the old custom launcher.
