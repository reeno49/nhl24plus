// SPDX-FileCopyrightText: Copyright 2026 nhlport
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>
#include "common/types.h"

class PKG;

namespace PkgExtract {

/// What a package or an extracted game is, from its param.sfo.
struct Info {
    std::string content_id; // packages only
    std::string title_id;
    std::string title;
    std::string app_ver;
    std::string version;
    std::string category;
    std::string kind = "unknown"; // base, patch, dlc or unknown
};

struct ProgressInfo {
    u32 files_done;
    u32 files_total;
    u64 bytes_done;
    u64 bytes_total;
    std::string name; // "-" once everything is written
};
using ProgressFn = std::function<void(const ProgressInfo&)>;

bool ReadSfo(const std::vector<u8>& sfo, Info& info);

/// Opens a package and reads what it is.
bool ReadInfo(PKG& pkg, const std::filesystem::path& pkg_path, Info& info, std::string& reason);

/// Writes every file of a package that PKG::Extract() has read.
bool WriteFiles(PKG& pkg, std::string& reason, const ProgressFn& progress);

/// nhl24.exe --extract-pkg <file> [--extract-to <game folder>]: installs a PS4 package (base
/// game -> the game folder, default <exe dir>/game; update -> <game folder>-UPDATE) and reports on stdout,
/// one line each: "pkg: ...", "target: <dir>", "files: <n> bytes: <total>",
/// "progress <files done> <files> <bytes done> <bytes> <name>", "done" or "error: <reason>".
/// Returns the process exit code.
/// info_only (--pkg-info): print the "pkg:" and "target:" lines and exit without writing.
int Run(const std::filesystem::path& pkg_path, std::optional<std::filesystem::path> target_dir,
        bool info_only);

} // namespace PkgExtract
