// SPDX-FileCopyrightText: Copyright 2026 nhlport
// SPDX-License-Identifier: GPL-2.0-or-later

#include <iostream>
#include <string>
#include <fmt/format.h>
#include "core/file_format/pkg.h"
#include "core/file_format/pkg_extract.h"
#include "core/file_format/psf.h"

namespace PkgExtract {

namespace {

int Fail(const std::string& reason) {
    std::cout << "error: " << (reason.empty() ? "unknown error" : reason) << std::endl;
    return 1;
}

void Progress(u32 files_done, u32 files_total, u64 bytes_done, u64 bytes_total,
              const std::string& name) {
    std::cout << fmt::format("progress {} {} {} {} {}", files_done, files_total, bytes_done,
                             bytes_total, name)
              << std::endl;
}

} // namespace

bool ReadSfo(const std::vector<u8>& sfo, Info& info) {
    PSF psf;
    if (sfo.empty() || !psf.Open(sfo)) {
        return false;
    }
    info.title = std::string(psf.GetString("TITLE").value_or(""));
    info.app_ver = std::string(psf.GetString("APP_VER").value_or(""));
    info.version = std::string(psf.GetString("VERSION").value_or(""));
    info.category = std::string(psf.GetString("CATEGORY").value_or(""));
    info.title_id = std::string(psf.GetString("TITLE_ID").value_or(info.title_id));
    info.kind = info.category == "gd"   ? "base"
                : info.category == "gp" ? "patch"
                : info.category == "ac" ? "dlc"
                                        : "unknown";
    return true;
}

bool ReadInfo(PKG& pkg, const std::filesystem::path& pkg_path, Info& info, std::string& reason) {
    if (!pkg.Open(pkg_path, reason)) {
        return false;
    }
    info.content_id = pkg.GetContentID();
    info.title_id = std::string{pkg.GetTitleID()};
    ReadSfo(pkg.sfo, info);
    return true;
}

bool WriteFiles(PKG& pkg, std::string& reason, const ProgressFn& progress) {
    const u32 n = pkg.GetNumberOfFiles();
    u32 files_total = 0;
    u64 bytes_total = 0;
    for (u32 i = 0; i < n; i++) {
        if (pkg.IsFile(i)) {
            files_total++;
            bytes_total += pkg.GetFileSize(i);
        }
    }
    u32 files_done = 0;
    u64 bytes_done = 0;
    for (u32 i = 0; i < n; i++) {
        if (!pkg.IsFile(i)) {
            continue;
        }
        const std::string& name = pkg.GetFileName(i);
        const u64 file_size = pkg.GetFileSize(i);
        progress({files_done, files_total, bytes_done, bytes_total, name});
        const bool ok = pkg.ExtractFiles(static_cast<int>(i), reason, [&](u64 done) {
            progress({files_done, files_total, bytes_done + std::min(done, file_size), bytes_total,
                      name});
        });
        if (!ok) {
            return false;
        }
        files_done++;
        bytes_done += file_size;
    }
    progress({files_total, files_total, bytes_total, bytes_total, "-"});
    return true;
}

int Run(const std::filesystem::path& pkg_path, std::optional<std::filesystem::path> target_dir,
        bool info_only) {
    PKG pkg;
    std::string reason;
    Info info;
    if (!ReadInfo(pkg, pkg_path, info, reason)) {
        return Fail(reason);
    }
    const std::string& kind = info.kind;
    std::cout << fmt::format("pkg: content_id={} title_id={} category={} kind={} app_ver={} "
                             "version={} flags=\"{}\" size={} title=\"{}\"",
                             info.content_id, info.title_id, info.category, kind, info.app_ver,
                             info.version, pkg.GetPkgFlags(), pkg.GetPkgSize(), info.title)
              << std::endl;
    if (kind != "base" && kind != "patch") {
        return Fail("only the base game (category gd) and its updates (gp) can be installed");
    }

    std::error_code ec;
    std::filesystem::path dir;
    // --extract-to names the game folder; updates go next to it into <game folder>-UPDATE,
    // the overlay the emulator mounts over /app0.
    const auto game_dir = target_dir ? *target_dir : std::filesystem::current_path(ec) / "game";
    dir = kind == "base" ? game_dir : std::filesystem::path(game_dir.string() + "-UPDATE");
    std::cout << "target: " << dir.string() << std::endl;
    if (info_only) {
        std::cout << "done" << std::endl;
        return 0;
    }
    std::filesystem::create_directories(dir, ec);
    if (ec) {
        return Fail("cannot create " + dir.string());
    }

    if (!pkg.Extract(pkg_path, dir, reason)) {
        return Fail(reason);
    }

    const u32 n = pkg.GetNumberOfFiles();
    u32 files_total = 0;
    u64 bytes_total = 0;
    for (u32 i = 0; i < n; i++) {
        if (pkg.IsFile(i)) {
            files_total++;
            bytes_total += pkg.GetFileSize(i);
        }
    }
    std::cout << fmt::format("files: {} bytes: {}", files_total, bytes_total) << std::endl;

    const bool ok = WriteFiles(pkg, reason, [](const ProgressInfo& p) {
        Progress(p.files_done, p.files_total, p.bytes_done, p.bytes_total, p.name);
    });
    if (!ok) {
        return Fail(reason);
    }
    std::cout << "done" << std::endl;
    return 0;
}

} // namespace PkgExtract
