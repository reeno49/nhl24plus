// SPDX-FileCopyrightText: Copyright 2026 NHL 24+
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

/// Which NHL 24 is played: Stock, or NHL24+ (our roster and the CBA salary cap patch). Chosen by
/// "edition" in user/nhlplus.json ("stock" or "nhl24plus"; NHLPORT_EDITION overrides it). Each has
/// its own save folder, so switching never moves or deletes a save: user/home for Stock,
/// user/home_nhl24plus for NHL24+ on game version 1.00 and user/home_nhl24plus_160 on 1.60.
/// Everything else in user/ is shared.
namespace Edition {

/// Decides the edition for this start and only reads files. Call before anything asks for the save
/// folder. NHL24+ is only used with game version 01.00 (payload/roster) or 01.60 (payload/roster_160).
void Choose(const std::filesystem::path& eboot);

/// Call before PrepareSaves(). When the game version differs from the last start (an update was
/// added or removed), first makes a copy of all save folders in user/save_backups (the newest 5
/// are kept), then records the version in user/saves_version.txt. Never moves or deletes a save.
/// Warns once when Stock saves use a custom roster and the game is not 1.00.
void CheckSaves();

/// Writes the log lines Choose() and CheckSaves() made before the log existed. Call once.
void LogPending();

/// Puts the roster in the NHL24+ saves and turns it on in the profile. Call once no other copy of
/// the game can be running, before the game starts. Does nothing for Stock, and goes back to Stock
/// when the roster can't be installed.
void PrepareSaves();

/// Call when the game has written and closed a save. Once the player is through the game's
/// first-time screens, they can restart it: it only loads the roster by itself in a start after
/// those.
void OnSaveClosed(std::string_view dir_name);

/// Call when the game has opened a save, so it isn't closed in the middle of writing one.
void OnSaveOpened(std::string_view dir_name);

/// After PrepareSaves(): whether this session may offer a restart.
bool MayNeedRestart();

/// What the game's window closing ends the process with: 0, or RestartHost::RestartCode.
int ExitCode();

bool IsNhl24Plus();

/// The NHL24+ save folder while that edition is played.
std::optional<std::filesystem::path> HomeDir();

/// The memory patch file of the NHL24+ edition (replay fix and CBA patch).
std::optional<std::filesystem::path> PatchFile();

/// Whether this entry of a memory patch file is left out: the CBA patch belongs to NHL24+, but
/// launcher.exe's Install roster writes it into the file Stock uses. Without any edition setting
/// (nhl24.exe started by launcher.exe) nothing is left out.
bool SkipsPatch(const std::string& name);

/// For the log.
std::string Describe();

} // namespace Edition
