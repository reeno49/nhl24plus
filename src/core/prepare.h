// SPDX-FileCopyrightText: Copyright 2026 NHL 24+
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <filesystem>
#include <optional>

namespace Prepare {

/// nhl24.exe --prepare [--game=<base .pkg or extracted game folder>]: RecompLauncher's setup step.
/// No window and no questions. Installs a package into <exe dir>/game_files, or uses an extracted
/// folder where it is (read only), then writes user/game_path.txt and, last, user/prepared.json.
/// Without --game it only confirms a finished install. Prints "progress <0-1> <text>" lines, and
/// "wrong-input game <reason>" when the picked file or folder is the wrong one.
/// Returns the process exit code.
/// `update`: the optional 1.60 update .pkg (--update=<pkg>). It is extracted to game_files-UPDATE,
/// which the emulator lays over the game. A game given without an update means no update: an old one
/// is set aside (renamed to game_files-UPDATE.off). Without --game nothing is removed.
int Run(const std::optional<std::filesystem::path>& input,
        const std::optional<std::filesystem::path>& update = std::nullopt);

#ifdef _WIN32
/// Handles the command line when it starts with --prepare (read as Unicode, unlike argv). Returns
/// nothing when it doesn't.
std::optional<int> RunFromCommandLine();
#endif

} // namespace Prepare
