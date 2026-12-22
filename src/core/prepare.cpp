// SPDX-FileCopyrightText: Copyright 2026 NHL 24+
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <chrono>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>
#include <fmt/format.h>
#include <nlohmann/json.hpp>
#include "common/logging/log.h"
#include "common/path_util.h"
#include "core/emulator_settings.h"
#include "core/file_format/pkg.h"
#include "core/file_format/pkg_extract.h"
#include "core/prepare.h"
#include "core/user_settings.h"

#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#include <vulkan/vulkan_core.h>
#endif

namespace Prepare {

namespace {

namespace fs = std::filesystem;
using Common::FS::PathToUTF8String;

constexpr u64 GiB = 1024ULL * 1024 * 1024;
constexpr u64 NeededBytes = 40 * GiB;
constexpr int StampVersion = 1;
constexpr const char* UpdateVersion = "01.60";
constexpr const char* DefaultUserName = "NHL24Plus";
constexpr const char* CannotWrite = "Couldn't write to the game's folder. Check that the drive "
                                    "isn't full or write-protected, then try again.";

/// A reason to stop, in words for the player. wrong_input: the picked file or folder is to blame.
struct Stop {
    std::string reason;
    bool wrong_input = false;
    const char* input_id = "game"; // which input is to blame
};

[[noreturn]] void Fail(std::string reason) {
    throw Stop{std::move(reason), false};
}

[[noreturn]] void WrongInput(std::string reason) {
    throw Stop{std::move(reason), true};
}

void Say(double fraction, const std::string& text) {
    std::cout << fmt::format("progress {:.3f} {}", fraction, text) << std::endl;
}

fs::path InstallDir() {
    return Common::FS::GetExecutableDirectory();
}

fs::path UserFile(const char* name) {
    return Common::FS::GetUserPath(Common::FS::PathType::UserDir) / name;
}

fs::path GameDir() {
    return InstallDir() / "game_files";
}

/// Written last; RecompLauncher's prepare.done.
fs::path StampFile() {
    return UserFile("prepared.json");
}

/// Present only while the game played is the one in game_files. RecompLauncher's folders.game
/// depends on it: without it, a folder the player keeps elsewhere is never taken for a spare copy.
fs::path InstalledMarker() {
    return UserFile("game_in_install.txt");
}

void WriteText(const fs::path& path, const std::string& text) {
    std::ofstream out{path, std::ios::binary | std::ios::trunc};
    out << text;
    out.close();
    if (!out) {
        Fail(CannotWrite);
    }
}

void RemoveFile(const fs::path& path) {
    std::error_code ec;
    fs::remove(path, ec);
    if (ec) {
        Fail(CannotWrite);
    }
}

/// `name` in the install folder, or name2, name3... when that's taken.
fs::path FreeName(const std::string& name) {
    std::error_code ec;
    auto path = InstallDir() / name;
    for (int i = 2; fs::exists(path, ec); i++) {
        path = InstallDir() / fmt::format("{}{}", name, i);
    }
    return path;
}

bool IsSupportedTitle(const std::string& title_id) {
    return title_id == "CUSA37933" || title_id == "CUSA37934";
}

void CheckGame(const PkgExtract::Info& info) {
    if (!IsSupportedTitle(info.title_id)) {
        WrongInput(fmt::format(
            "That's a different game{}. Choose NHL 24 for PS4 (CUSA37933 or CUSA37934).",
            info.title_id.empty() ? "" : " (" + info.title_id + ")"));
    }
    if (info.kind == "patch") {
        WrongInput("That's the NHL 24 update, not the game itself. Choose the base game "
                   "(version 1.00).");
    }
    if (info.kind != "base") {
        WrongInput("That's an NHL 24 add-on, not the game itself. Choose the base game "
                   "(version 1.00).");
    }
    if (info.app_ver != "01.00") {
        WrongInput(fmt::format("That copy is version {}. NHL 24+ needs the original version 1.00.",
                               info.app_ver.empty() ? "unknown" : info.app_ver));
    }
}

/// What an extracted game folder is, from its param.sfo; nothing when that can't be read.
std::optional<PkgExtract::Info> ReadFolder(const fs::path& dir) {
    std::ifstream in{dir / "sce_sys" / "param.sfo", std::ios::binary};
    const std::vector<u8> data{std::istreambuf_iterator<char>{in}, {}};
    PkgExtract::Info info;
    // The reader doesn't check sizes, so a cut-off file is refused here.
    if (data.size() < 0x100 || !PkgExtract::ReadSfo(data, info)) {
        return std::nullopt;
    }
    return info;
}

u64 CountFiles(const fs::path& dir) {
    u64 n = 0;
    std::error_code ec;
    for (fs::recursive_directory_iterator it{dir, ec}, end; !ec && it != end; it.increment(ec)) {
        std::error_code file_ec;
        n += it->is_regular_file(file_ec) ? 1 : 0;
    }
    return n;
}

bool SamePath(const fs::path& a, const fs::path& b) {
    std::error_code ec;
    return fs::equivalent(a, b, ec) && !ec;
}

/// The last finished setup (user/prepared.json).
struct Stamp {
    bool installed = false; // the game is in game_files, put there from a package
    fs::path game_dir;      // the folder the game is played from
    fs::path input;         // what the player picked
    std::string content_id;
    u64 pkg_size = 0;
    u64 files = 0;
    // The 1.60 update we extracted into game_files-UPDATE, when there is one.
    bool has_update = false;
    std::string update_content_id;
    u64 update_pkg_size = 0;
    u64 update_files = 0;
};

fs::path FromUtf8(const std::string& text) {
    return fs::path{std::u8string{text.begin(), text.end()}};
}

std::optional<Stamp> ReadStamp() {
    try {
        std::ifstream in{StampFile()};
        if (!in) {
            return std::nullopt;
        }
        const auto j = nlohmann::json::parse(in);
        if (j.at("version").get<int>() != StampVersion) {
            return std::nullopt;
        }
        Stamp s;
        s.installed = j.at("installed").get<bool>();
        // Relative when it's inside the install, so a moved install still works.
        s.game_dir = InstallDir() / FromUtf8(j.at("game_dir").get<std::string>());
        s.input = FromUtf8(j.at("input").get<std::string>());
        s.content_id = j.at("content_id").get<std::string>();
        s.pkg_size = j.at("pkg_size").get<u64>();
        s.files = j.at("files").get<u64>();
        if (j.contains("update")) {
            const auto& u = j.at("update");
            s.has_update = true;
            s.update_content_id = u.at("content_id").get<std::string>();
            s.update_pkg_size = u.at("pkg_size").get<u64>();
            s.update_files = u.at("files").get<u64>();
        }
        return s;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

void WriteStamp(const Stamp& s, bool in_install) {
    nlohmann::json j;
    j["version"] = StampVersion;
    j["installed"] = s.installed;
    j["game_dir"] = in_install ? "game_files" : PathToUTF8String(s.game_dir);
    j["input"] = PathToUTF8String(s.input);
    j["content_id"] = s.content_id;
    j["pkg_size"] = s.pkg_size;
    j["files"] = s.files;
    if (s.has_update) {
        j["update"] = {{"content_id", s.update_content_id},
                       {"pkg_size", s.update_pkg_size},
                       {"files", s.update_files}};
    }
    // Renamed into place, so a run stopped while writing never leaves half a stamp.
    const auto temp = UserFile("prepared.json.tmp");
    WriteText(temp, j.dump(2));
    std::error_code ec;
    fs::rename(temp, StampFile(), ec);
    if (ec) {
        Fail(CannotWrite);
    }
}

/// Whether the game a stamp points at is still all there.
bool Intact(const Stamp& s) {
    std::error_code ec;
    if (!fs::is_regular_file(s.game_dir / "eboot.bin", ec)) {
        return false;
    }
    const auto info = ReadFolder(s.game_dir);
    if (!info || !IsSupportedTitle(info->title_id) || info->kind != "base" ||
        info->app_ver != "01.00") {
        return false;
    }
    return !s.installed || CountFiles(s.game_dir) >= s.files;
}

/// The path as the emulator reads game_path.txt (in the system code page), or nothing when that
/// can't hold it.
std::optional<std::string> AsGamePath(const fs::path& path) {
#ifdef _WIN32
    const std::wstring wide = path.wstring();
    const bool utf8 = GetACP() == CP_UTF8;
    BOOL lost = FALSE;
    const DWORD flags = utf8 ? 0 : WC_NO_BEST_FIT_CHARS;
    BOOL* const lost_ptr = utf8 ? nullptr : &lost;
    const int length = static_cast<int>(wide.size());
    const int size =
        WideCharToMultiByte(CP_ACP, flags, wide.data(), length, nullptr, 0, nullptr, lost_ptr);
    if (size <= 0 || lost) {
        return std::nullopt;
    }
    std::string out(static_cast<size_t>(size), '\0');
    WideCharToMultiByte(CP_ACP, flags, wide.data(), length, out.data(), size, nullptr, lost_ptr);
    return out;
#else
    return path.string();
#endif
}

/// Sets game_files-UPDATE aside (renamed, never deleted): the emulator lays that folder over the
/// game by itself, so a folder we don't know about, or one the player no longer wants, must go.
void TurnOffUpdate() {
    const auto update = InstallDir() / "game_files-UPDATE";
    std::error_code ec;
    if (!fs::is_directory(update, ec)) {
        return;
    }
    const auto off = FreeName("game_files-UPDATE.off");
    // Something like a virus scanner can hold a file open for a moment, so it's tried for a while.
    for (int i = 0; i < 20; i++) {
        if (i != 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds{500});
        }
        fs::rename(update, off, ec);
        if (!ec) {
            break;
        }
    }
    if (ec) {
        Fail("Couldn't turn off the 1.60 update (the game_files-UPDATE folder). Close the game and "
             "any window showing that folder, then try again.");
    }
    LOG_INFO(Loader, "Renamed game_files-UPDATE to {}", PathToUTF8String(off.filename()));
}

void EnsureUserName() {
    std::error_code ec;
    if (fs::exists(UserFile("users.json"), ec)) {
        return;
    }
    auto& manager = UserSettings.GetUserManager();
    auto users = manager.CreateDefaultUsers();
    for (size_t i = 0; i < users.user.size(); i++) {
        users.user[i].user_name =
            i == 0 ? std::string{DefaultUserName} : fmt::format("{}-{}", DefaultUserName, i + 1);
    }
    manager.GetUsers() = users;
    if (!UserSettings.Save()) {
        Fail(CannotWrite);
    }
}

std::string UpdateDirName() {
    return "game_files-UPDATE";
}

fs::path UpdateDir() {
    return InstallDir() / UpdateDirName();
}

/// Makes game_files-UPDATE agree with the stamp: kept when it is the update we installed and it is
/// all there, set aside otherwise (a folder we didn't put there is never trusted).
void SettleUpdate(Stamp& s) {
    std::error_code ec;
    if (s.has_update) {
        const auto info = ReadFolder(UpdateDir());
        if (info && info->app_ver == UpdateVersion && CountFiles(UpdateDir()) >= s.update_files) {
            return;
        }
        LOG_WARNING(Loader, "The 1.60 update folder is missing or incomplete; playing 1.00");
        s.has_update = false;
    }
    TurnOffUpdate();
}

/// Everything a finished setup leaves besides the game's files. The stamp goes last.
/// The setup tick "Start with updated rosters?" (--updated-rosters). Off sends nothing.
bool g_rosters_answer = false;
// The setup tick "Remove the 1.60 update" (--remove-update). Off sends nothing.
bool g_remove_update = false;

/// Makes the setup answer the starting value of "edition" in user/nhlplus.json, but only when it is
/// new: user/edition_answer.txt holds the answer applied last time. Same answer again (setup run a
/// second time) = the player's own choice in the settings stays. First setup never turns an existing
/// NHL24+ choice off. A broken nhlplus.json is kept as nhlplus.json.bad and replaced.
void ApplyEditionAnswer() {
    const std::string answer = g_rosters_answer ? "nhl24plus" : "stock";
    const auto record = UserFile("edition_answer.txt");
    std::string last;
    {
        std::ifstream in{record};
        std::getline(in, last);
        while (!last.empty() && (last.back() == '\r' || last.back() == ' ')) {
            last.pop_back();
        }
    }
    if (last == answer) {
        return;
    }
    const auto file = UserFile("nhlplus.json");
    nlohmann::json j = nlohmann::json::object();
    bool had_edition = false;
    std::error_code ec;
    if (fs::is_regular_file(file, ec)) {
        try {
            std::ifstream in{file};
            j = nlohmann::json::parse(in);
            if (!j.is_object()) {
                throw std::runtime_error("not an object");
            }
            had_edition = j.contains("edition");
        } catch (const std::exception& e) {
            LOG_WARNING(Loader, "nhlplus.json unreadable ({}), kept as nhlplus.json.bad", e.what());
            fs::copy_file(file, UserFile("nhlplus.json.bad"), fs::copy_options::overwrite_existing,
                          ec);
            j = nlohmann::json::object();
        }
    }
    const bool downgrade = last.empty() && had_edition && answer == "stock";
    const bool needed = !(last.empty() && answer == "stock" && !fs::is_regular_file(file, ec));
    if (!downgrade && needed) {
        j["edition"] = answer;
        const auto temp = UserFile("nhlplus.json.tmp");
        WriteText(temp, j.dump(2));
        fs::rename(temp, file, ec);
        if (ec) {
            Fail(CannotWrite);
        }
        LOG_INFO(Loader, "Edition set from the setup answer: {}", answer);
    }
    WriteText(record, answer);
}

void Finish(Stamp& s) {
    SettleUpdate(s);
    const bool in_install = SamePath(s.game_dir, GameDir());
    // Relative to the exe when it's inside the install, so a moved install still works.
    const auto text =
        AsGamePath(in_install ? fs::path{"game_files"} / "eboot.bin" : s.game_dir / "eboot.bin");
    if (!text) {
        Fail(CannotWrite); // not reached: UseFolder() checked it
    }
    EnsureUserName();
    WriteText(UserFile("game_path.txt"), *text);
    if (in_install) {
        WriteText(InstalledMarker(), "The game is played from the game_files folder.\r\n");
    } else {
        RemoveFile(InstalledMarker());
    }
    ApplyEditionAnswer();
    WriteStamp(s, in_install);
}

#ifdef _WIN32
/// Highest Vulkan version any graphics device reports. 0: no driver or no device. Nothing: it
/// couldn't be told, which never stops the setup.
std::optional<u32> HighestVulkanVersion() {
    const HMODULE lib = LoadLibraryW(L"vulkan-1.dll");
    if (!lib) {
        return 0;
    }
    const auto create =
        reinterpret_cast<PFN_vkCreateInstance>(GetProcAddress(lib, "vkCreateInstance"));
    const auto enumerate = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(
        GetProcAddress(lib, "vkEnumeratePhysicalDevices"));
    const auto properties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
        GetProcAddress(lib, "vkGetPhysicalDeviceProperties"));
    const auto destroy =
        reinterpret_cast<PFN_vkDestroyInstance>(GetProcAddress(lib, "vkDestroyInstance"));
    if (!create || !enumerate || !properties || !destroy) {
        return std::nullopt;
    }
    VkApplicationInfo app{};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    info.pApplicationInfo = &app;
    VkInstance instance{};
    if (create(&info, nullptr, &instance) != VK_SUCCESS) {
        app.apiVersion = 0; // plain 1.0, so an old loader still lists its devices
        if (create(&info, nullptr, &instance) != VK_SUCCESS) {
            return 0;
        }
    }
    std::optional<u32> best = 0;
    u32 count = 0;
    if (enumerate(instance, &count, nullptr) == VK_SUCCESS && count != 0) {
        std::vector<VkPhysicalDevice> devices(count);
        if (enumerate(instance, &count, devices.data()) >= 0) {
            for (u32 i = 0; i < count; i++) {
                VkPhysicalDeviceProperties props{};
                properties(devices[i], &props);
                best = std::max(*best, props.apiVersion);
            }
        } else {
            best.reset();
        }
    }
    destroy(instance, nullptr);
    return best;
}

void CheckVulkan() {
    const auto version = HighestVulkanVersion();
    if (!version) {
        LOG_WARNING(Loader, "Vulkan version unknown");
        return;
    }
    const u32 major = VK_API_VERSION_MAJOR(*version);
    const u32 minor = VK_API_VERSION_MINOR(*version);
    LOG_INFO(Loader, "Vulkan {}.{}", major, minor);
    if (*version == 0) {
        Fail("Your PC doesn't seem to have a Vulkan graphics driver, which the game needs. Install "
             "the latest driver for your graphics card from NVIDIA, AMD or Intel, restart your PC, "
             "then try again.");
    }
    if (*version < VK_API_VERSION_1_3) {
        Fail(fmt::format("Your graphics card or driver is too old for this game. It needs Vulkan "
                         "1.3, and yours only supports {}.{}. Update your graphics driver from "
                         "NVIDIA, AMD or Intel and try again. If it still says this, your graphics "
                         "card can't run the game.",
                         major, minor));
    }
}
#else
void CheckVulkan() {}
#endif

void CheckSpace(u64 needed = NeededBytes) {
    std::error_code ec;
    const auto space = fs::space(InstallDir(), ec);
    if (ec || space.available >= needed) {
        return;
    }
    Fail(fmt::format("There isn't enough free disk space to install {}. It needs about {} GB "
                     "free on drive {}, and there is {:.1f} GB. Free up some space, then try "
                     "again.",
                     needed == NeededBytes ? "the game" : "the update",
                     (needed + GiB - 1) / GiB, PathToUTF8String(InstallDir().root_name()),
                     static_cast<double>(space.available) / GiB));
}

/// Renames a folder. Virus scanners can hold new files open for a moment, so it's tried for a
/// while.
void MoveDir(const fs::path& from, const fs::path& to) {
    std::error_code ec;
    for (int i = 0; i < 40; i++) {
        fs::rename(from, to, ec);
        if (!ec) {
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{500});
    }
    LOG_ERROR(Loader, "Cannot rename {} to {}: {}", PathToUTF8String(from), PathToUTF8String(to),
              ec.value());
    Fail("Couldn't put the game's files in place. Close the game and any window showing the "
         "game_files folder, then try again.");
}

void RemoveDir(const fs::path& dir) {
    std::error_code ec;
    fs::remove_all(dir, ec);
    if (ec) {
        Fail(fmt::format("Couldn't clear the {} folder of a setup that was stopped. Close any "
                         "window showing that folder, then try again.",
                         PathToUTF8String(dir.filename())));
    }
}

/// Whether `dir` holds every file of the package that was opened into `partial`, each with its
/// full size.
bool HoldsPackage(const PKG& pkg, const fs::path& partial, const fs::path& dir) {
    const auto has = [&](const fs::path& file, u64 size) {
        std::error_code ec;
        const auto there = fs::file_size(dir / file.lexically_relative(partial), ec);
        return !ec && there == size;
    };
    for (u32 i = 0; i < pkg.GetNumberOfFiles(); i++) {
        if (pkg.IsFile(i) && !has(pkg.GetFilePath(i), pkg.GetFileSize(i))) {
            return false;
        }
    }
    // The sce_sys files Extract() writes aren't in that list.
    std::error_code ec;
    for (fs::recursive_directory_iterator it{partial, ec}, end; !ec && it != end;
         it.increment(ec)) {
        std::error_code file_ec;
        if (it->is_regular_file(file_ec) && !has(it->path(), it->file_size(file_ec))) {
            return false;
        }
    }
    return !ec;
}

[[noreturn]] void ExtractFailed(const std::string& reason) {
    LOG_ERROR(Loader, "Extraction failed: {}", reason);
    if (reason.starts_with("Write failed") || reason.starts_with("Cannot write")) {
        Fail("Couldn't write the game's files. Check that the drive isn't full or write-protected, "
             "then try again.");
    }
    if (reason.starts_with("Cannot open") || reason.starts_with("Cannot reopen")) {
        WrongInput("That file can't be opened any more. Check that its drive is connected, then "
                   "choose it again.");
    }
    WrongInput("That game package is damaged or incomplete. Get a fresh copy of it, then choose it "
               "again.");
}

/// Puts the game in game_files. It's written to game_files.partial first and renamed once it's all
/// there, so a run that was stopped never leaves something that looks installed.
/// `replaces_ours`: the game_files there now came from an earlier setup, not from the player.
/// Where a package goes and how it is told to the player. `lo`..`hi` is its share of the progress.
struct Target {
    fs::path dir;     // game_files or game_files-UPDATE
    std::string what; // "the game" or "the 1.60 update"
    u64 needed;       // free space needed when nothing is there yet
    double lo, hi;
};

/// Returns how many files the folder holds.
u64 InstallInto(const Target& t, const fs::path& input, PKG& pkg, bool replaces_ours) {
    const auto partial = fs::path{t.dir.string() + ".partial"};
    RemoveDir(partial);

    std::error_code ec;
    std::string reason;
    const bool have_old = fs::exists(t.dir, ec);
    if (!have_old) {
        CheckSpace(t.needed);
    }
    fs::create_directories(partial, ec);
    if (!pkg.Extract(input, partial, reason)) {
        RemoveDir(partial);
        ExtractFailed(reason);
    }
    if (have_old) {
        Say(t.lo, fmt::format("Checking {} already here", t.what));
        if (HoldsPackage(pkg, partial, t.dir)) {
            RemoveDir(partial);
            return CountFiles(t.dir);
        }
        CheckSpace(t.needed);
    }

    std::chrono::steady_clock::time_point shown{};
    const auto show = [&](const PkgExtract::ProgressInfo& progress) {
        const auto now = std::chrono::steady_clock::now();
        if (now - shown < std::chrono::milliseconds{500}) {
            return;
        }
        shown = now;
        const double total = static_cast<double>(std::max<u64>(progress.bytes_total, 1));
        const double done = static_cast<double>(progress.bytes_done);
        Say(t.lo + (t.hi - t.lo) * done / total,
            fmt::format("Installing {} ({:.1f} of {:.1f} GB)", t.what, done / GiB, total / GiB));
    };
    if (!PkgExtract::WriteFiles(pkg, reason, show)) {
        RemoveDir(partial);
        ExtractFailed(reason);
    }
    Say(t.hi, "Checking the installed files");
    if (!HoldsPackage(pkg, partial, partial)) {
        RemoveDir(partial);
        ExtractFailed("Write failed: a file is shorter than it should be");
    }
    const u64 files = CountFiles(partial);

    // The old folder steps aside, and is deleted only when an earlier setup made it.
    const auto old = FreeName(PathToUTF8String(t.dir.filename()) + ".old");
    if (have_old) {
        MoveDir(t.dir, old);
    }
    MoveDir(partial, t.dir);
    if (have_old && replaces_ours) {
        fs::remove_all(old, ec);
    }
    return files;
}

Stamp InstallPackage(const fs::path& input, PKG& pkg, const PkgExtract::Info& info,
                     bool replaces_ours, bool with_update) {
    Stamp s;
    s.installed = true;
    s.game_dir = GameDir();
    s.input = input;
    s.content_id = info.content_id;
    s.pkg_size = pkg.GetPkgSize();
    s.files = InstallInto({GameDir(), "the game", NeededBytes, 0.01, with_update ? 0.86 : 0.98},
                          input, pkg, replaces_ours);
    return s;
}

/// The optional 1.60 update package, opened and checked before anything is changed.
struct UpdateInput {
    fs::path path;
    PKG pkg;
    PkgExtract::Info info;
    u64 size = 0;
};

[[noreturn]] void WrongUpdate(const std::string& reason) {
    throw Stop{reason, true, "update"};
}

void CheckUpdate(UpdateInput& u, const fs::path& given) {
    std::error_code ec;
    u.path = fs::absolute(given, ec).lexically_normal();
    if (!fs::is_regular_file(u.path, ec)) {
        WrongUpdate("The update file isn't there. Choose the NHL 24 update .pkg again, or leave "
                    "this empty to play version 1.00.");
    }
    std::string reason;
    if (!PkgExtract::ReadInfo(u.pkg, u.path, u.info, reason)) {
        LOG_ERROR(Loader, "Cannot read the update package: {}", reason);
        WrongUpdate("That isn't a PS4 update package, or it's damaged. Choose the NHL 24 update "
                    ".pkg (version 1.60), or leave this empty.");
    }
    if (!IsSupportedTitle(u.info.title_id)) {
        WrongUpdate(fmt::format("That's a different game{}. Choose the NHL 24 update (version "
                                "1.60) or leave this empty.",
                                u.info.title_id.empty() ? "" : " (" + u.info.title_id + ")"));
    }
    if (u.info.kind == "base") {
        WrongUpdate("That's the game itself, not the update. Put it in the first box, and choose "
                    "the NHL 24 update (version 1.60) here, or leave this empty.");
    }
    if (u.info.kind != "patch") {
        WrongUpdate("That's an NHL 24 add-on, not the update. Choose the NHL 24 update (version "
                    "1.60) or leave this empty.");
    }
    if (u.info.app_ver != UpdateVersion) {
        WrongUpdate(fmt::format("That update is version {}. Only the version 1.60 update works. "
                                "Choose that one or leave this empty.",
                                u.info.app_ver.empty() ? "unknown" : u.info.app_ver));
    }
    u.size = u.pkg.GetPkgSize();
    if (u.pkg.GetPkgHeader().pkg_size > u.size) {
        WrongUpdate("That update package is incomplete (the download or copy didn't finish). Get "
                    "the whole file, then choose it again.");
    }
}

/// The update has to be the one of the game that is installed.
void CheckUpdateMatches(const UpdateInput& u, const std::string& base_title_id) {
    if (!base_title_id.empty() && u.info.title_id != base_title_id) {
        WrongUpdate(fmt::format("That update is for {}, but your game is {}. Choose the update "
                                "that matches your game, or leave this empty.",
                                u.info.title_id, base_title_id));
    }
}

/// Puts the 1.60 update beside the game, or takes it away. `remove`: the player ticked "Remove the
/// 1.60 update". Without the tick an update that is there stays, also when no update file was given:
/// RecompLauncher leaves the file out once the player has deleted or moved it.
void ApplyUpdate(Stamp& s, UpdateInput* u, bool remove, double lo, double hi) {
    if (!u) {
        if (remove && s.has_update) {
            LOG_INFO(Loader, "The 1.60 update was removed: playing 1.00");
            s.has_update = false; // Finish() sets the folder aside, renamed
        }
        return;
    }
    if (!s.installed) {
        WrongUpdate("The update can only be added when the game is installed from its .pkg file. "
                    "To use your own game folder, set it up without the update.");
    }
    if (s.has_update && s.update_content_id == u->info.content_id &&
        s.update_pkg_size == u->size) {
        return; // same update; Finish() checks the folder is still all there
    }
    // A folder that is there and not ours is set aside, never deleted.
    const u64 needed = u->size + u->size / 8;
    s.update_files = InstallInto({UpdateDir(), "the 1.60 update", needed, lo, hi}, u->path, u->pkg,
                                 s.has_update);
    s.has_update = true;
    s.update_content_id = u->info.content_id;
    s.update_pkg_size = u->size;
}

/// An extracted game the player has: used where it is, never written to.
Stamp UseFolder(const fs::path& dir) {
    std::error_code ec;
    if (!fs::is_regular_file(dir / "eboot.bin", ec)) {
        WrongInput("That folder doesn't have the game in it. Choose the folder that holds "
                   "eboot.bin.");
    }
    const auto info = ReadFolder(dir);
    if (!info) {
        WrongInput("That folder is missing part of the game (sce_sys\\param.sfo). Choose a "
                   "complete NHL 24 folder, or your .pkg file.");
    }
    CheckGame(*info);
    if (!SamePath(dir, GameDir())) {
        // The emulator lays these over the game by itself, and they aren't ours to rename.
        for (const char* suffix : {"-UPDATE", "-patch"}) {
            auto update = dir;
            update += suffix;
            if (fs::exists(update, ec)) {
                WrongInput(fmt::format(
                    "The folder \"{}\" next to that game is an update, which NHL 24+ can't use "
                    "yet. Rename it or move it somewhere else, then try again.",
                    PathToUTF8String(update.filename())));
            }
        }
    }
    if (!AsGamePath(dir)) {
        WrongInput("The path of that folder has letters the game can't read. Move the folder to a "
                   "simple place like C:\\Games\\NHL24, then choose it again.");
    }
    Stamp s;
    s.game_dir = dir;
    s.input = dir;
    return s;
}

/// RecompLauncher keeps the "Remove the 1.60 update" tick on for later setups, so a player who wants
/// 1.60 back can pick the update file and see nothing happen. Said last, and left up for a moment.
void SayUpdateNotAdded() {
    Say(0.99, "1.60 was NOT added, because \"Remove the 1.60 update?\" is still ticked. To add it, "
              "turn that tick off and set up again.");
    std::this_thread::sleep_for(std::chrono::seconds{4});
}

void RunChecked(const std::optional<fs::path>& picked, const std::optional<fs::path>& update) {
    Say(0, "Checking your copy of the game");
    std::error_code ec;
    auto stamp = ReadStamp();
    const bool ready = stamp && Intact(*stamp);

    // The update package is looked at first, so a wrong one stops the run before anything is written.
    // The "Remove the 1.60 update" tick wins over a chosen update file: the box may still hold the
    // file from an earlier setup.
    std::optional<UpdateInput> up;
    const bool update_ignored = update && g_remove_update;
    if (update_ignored) {
        LOG_INFO(Loader, "Update package ignored: Remove the 1.60 update was ticked");
    } else if (update) {
        up.emplace();
        CheckUpdate(*up, *update);
    }

    // The game is already set up (or only the update changes): finish with the stamp as it is.
    const auto already_built = [&] {
        auto s = *stamp;
        if (up) {
            const auto info = ReadFolder(s.game_dir);
            CheckUpdateMatches(*up, info ? info->title_id : "");
        }
        const bool had = s.has_update;
        const bool same = up && s.has_update && s.update_content_id == up->info.content_id &&
                          s.update_pkg_size == up->size;
        // The old stamp stays until Finish() replaces it. The game itself isn't touched here, so when
        // the update can't be changed the player still has a working setup, and can try again without
        // the game's package. SettleUpdate() sorts out an update folder that doesn't match.
        ApplyUpdate(s, up ? &*up : nullptr, g_remove_update, 0.02, 0.98);
        Finish(s);
        if (update_ignored && !had) { // nothing to remove: they may have wanted to add it
            SayUpdateNotAdded();
        }
        const bool unchanged = s.has_update == had && !(up && !same);
        std::cout << (unchanged ? "progress 1 Already built" : "progress 1 Ready to play")
                  << std::endl;
    };

    if (!picked) {
        if (!ready) {
            WrongInput("Choose your NHL 24 game: the .pkg file, or the folder of an extracted "
                       "copy.");
        }
        return already_built();
    }

    auto input = fs::absolute(*picked, ec).lexically_normal();
    if (!input.has_filename()) {
        input = input.parent_path(); // a trailing slash
    }
    if (!fs::exists(input, ec)) {
        // The package of a finished install isn't needed any more.
        if (ready && stamp->installed && input == stamp->input) {
            return already_built();
        }
        WrongInput("That file or folder isn't there any more. Choose it again.");
    }

    if (fs::is_directory(input, ec)) {
        auto s = UseFolder(input);
        if (up) {
            WrongUpdate("The update can only be added when the game is installed from its .pkg "
                        "file. To use your own game folder, leave the update box empty.");
        }
        if (ready && SamePath(stamp->game_dir, input)) {
            return already_built();
        }
        CheckVulkan();
        RemoveFile(StampFile());
        Finish(s);
    } else {
        PKG pkg;
        PkgExtract::Info info;
        std::string reason;
        if (!PkgExtract::ReadInfo(pkg, input, info, reason)) {
            LOG_ERROR(Loader, "Cannot read the package: {}", reason);
            if (reason.starts_with("Cannot open")) {
                WrongInput("That file can't be opened. Close any program using it, then try "
                           "again.");
            }
            WrongInput("That isn't a PS4 game package, or it's damaged. Choose your NHL 24 .pkg "
                       "file.");
        }
        CheckGame(info);
        if (up) {
            CheckUpdateMatches(*up, info.title_id);
        }
        if (pkg.GetPkgHeader().pkg_size > pkg.GetPkgSize()) {
            WrongInput("That game package is incomplete (the download or copy didn't finish). Get "
                       "the whole file, then choose it again.");
        }
        if (ready && stamp->installed && stamp->content_id == info.content_id &&
            stamp->pkg_size == pkg.GetPkgSize()) {
            return already_built();
        }
        CheckVulkan();
        // From here on a run that doesn't finish must not count as installed.
        RemoveFile(StampFile());
        auto s = InstallPackage(input, pkg, info, stamp && stamp->installed, up.has_value());
        // A new game package starts without an update; the one in the stamp belonged to the old game.
        if (stamp && stamp->has_update && stamp->content_id == info.content_id) {
            s.has_update = stamp->has_update;
            s.update_content_id = stamp->update_content_id;
            s.update_pkg_size = stamp->update_pkg_size;
            s.update_files = stamp->update_files;
        }
        const bool had = s.has_update;
        ApplyUpdate(s, up ? &*up : nullptr, g_remove_update, 0.86, 0.98);
        Finish(s);
        if (update_ignored && !had) {
            SayUpdateNotAdded();
        }
    }
    std::cout << "progress 1 Ready to play" << std::endl;
}

} // namespace

int Run(const std::optional<fs::path>& input, const std::optional<fs::path>& update) {
    try {
        // The log goes to its file only: the launcher shows what's printed to the player.
        EmulatorSettings.SetLogType("msvc");
        Common::Log::Setup("prepare.log");
#ifdef _WIN32
        // Two runs at once would fight over the same files. Windows lets go of it however we end.
        const HANDLE mutex = CreateMutexW(nullptr, TRUE, L"Local\\NHL24PC_Prepare");
        if (mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
            Fail("The game is already being set up. Wait for that to finish.");
        }
#endif
        RunChecked(input, update);
        return 0;
    } catch (const Stop& stop) {
        LOG_ERROR(Loader, "Setup stopped: {}", stop.reason);
        std::cout << (stop.wrong_input ? std::string{"wrong-input "} + stop.input_id + " " : "")
                  << stop.reason << std::endl;
    } catch (const std::exception& e) {
        std::cout << "The setup couldn't finish (" << e.what()
                  << "). If the game's folder has unusual letters in its path, move it to a simple "
                     "place like C:\\Games, then try again."
                  << std::endl;
    }
    return 1;
}

#ifdef _WIN32
std::optional<int> RunFromCommandLine() {
    int count = 0;
    wchar_t** const list = CommandLineToArgvW(GetCommandLineW(), &count);
    if (!list) {
        return std::nullopt;
    }
    const std::vector<std::wstring> args(list, list + count);
    LocalFree(list);
    // Only as the first argument, so it can never be one meant for the game.
    if (args.size() < 2 || args[1] != L"--prepare") {
        return std::nullopt;
    }
    std::optional<fs::path> input;
    std::optional<fs::path> update;
    for (size_t i = 2; i < args.size(); i++) {
        constexpr std::wstring_view Flag = L"--game=";
        if (args[i].starts_with(Flag)) {
            input = args[i].substr(Flag.size());
        } else if (args[i] == L"--game" && i + 1 < args.size()) {
            input = args[++i];
        } else if (args[i].starts_with(L"--update=")) {
            update = args[i].substr(9);
        } else if (args[i] == L"--update" && i + 1 < args.size()) {
            update = args[++i];
        } else if (args[i] == L"--remove-update") {
            g_remove_update = true;
        } else if (args[i] == L"--updated-rosters") {
            g_rosters_answer = true;
        }
    }
    if (input && input->empty()) {
        input.reset();
    }
    if (update && update->empty()) {
        update.reset();
    }
    return Run(input, update);
}
#endif

} // namespace Prepare
