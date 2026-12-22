// SPDX-FileCopyrightText: Copyright 2026 NHL 24+
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <ctime>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <thread>
#include <vector>
#include <SDL3/SDL_events.h>
#include <SDL3/SDL_messagebox.h>
#include <fmt/format.h>
#include <nlohmann/json.hpp>
#include "common/logging/log.h"
#include "common/path_util.h"
#include "common/port_version.h"
#include "core/edition.h"
#include "core/emulator_settings.h"
#include "core/file_format/pkg_extract.h"
#include "core/pc_info.h"
#include "core/restart_host.h"
#include "core/roster_profile.h"
#include "core/user_settings.h"

#ifdef _WIN32
#include <windows.h>
#endif

namespace Edition {

namespace {

namespace fs = std::filesystem;
using Common::FS::PathToUTF8String;
using RosterProfile::Bytes;

constexpr const char* BaseVersion = "01.00";
constexpr const char* UpdateVersion = "01.60";
// NHL24+ saves per game version. The 1.60 game numbers its players differently, so a roster or a
// Franchise made on one version can crash the other.
constexpr const char* HomeName = "home_nhl24plus";
constexpr const char* HomeName160 = "home_nhl24plus_160";

bool has_setting = false;
bool active = false;
std::string why_stock; // when NHL24+ is selected but not played
std::string title_id;
std::string game_version; // what is played: the update's APP_VER when one is laid over the game
// Lines made before the game log exists; written by LogPending() once it does.
std::vector<std::pair<bool, std::string>> pending_log;

void Later(bool warning, std::string text) {
    pending_log.emplace_back(warning, std::move(text));
}

std::atomic<bool> waits_for_profile = false;
fs::path profile_dir; // while waiting
std::atomic<int> open_saves = 0;
std::atomic<bool> restarts = false;
std::atomic<s64> last_save_ms = 0;

s64 NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

[[noreturn]] void Fail(const std::string& what) {
    throw std::runtime_error{what};
}

fs::path UserFile(const char* name) {
    return Common::FS::GetUserPath(Common::FS::PathType::UserDir) / name;
}

bool IsSupported(const std::string& version) {
    return version == BaseVersion || version == UpdateVersion;
}

/// The shipped files both game versions use (nhl24.xml has the patches of each).
fs::path SharedPayload() {
    return Common::FS::GetExecutableDirectory() / "payload" / "roster";
}

/// The shipped roster for the game version that is played.
fs::path Payload() {
    return game_version == UpdateVersion
               ? Common::FS::GetExecutableDirectory() / "payload" / "roster_160"
               : SharedPayload();
}

bool IsFile(const fs::path& path) {
    std::error_code ec;
    return fs::is_regular_file(path, ec);
}

bool IsDir(const fs::path& path) {
    std::error_code ec;
    return fs::is_directory(path, ec);
}

bool IsSave(const fs::path& dir) {
    return IsFile(dir / "DATA") && IsFile(dir / "INDEX");
}

Bytes ReadAll(const fs::path& path) {
    std::ifstream in{path, std::ios::binary};
    Bytes data{std::istreambuf_iterator<char>{in}, {}};
    if (!in.is_open() || in.bad()) {
        Fail("cannot read " + PathToUTF8String(path));
    }
    return data;
}

void WriteAll(const fs::path& path, const void* data, size_t size) {
    std::ofstream out{path, std::ios::binary | std::ios::trunc};
    out.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
    out.close();
    if (!out) {
        Fail("cannot write " + PathToUTF8String(path));
    }
}

/// "nhl24plus" or anything else for Stock.
std::string ReadSetting() {
    const auto file = UserFile("nhlplus.json");
    // A start from RecompLauncher without the file is Stock; without either, launcher.exe is used.
    has_setting = IsFile(file) || IsFile(UserFile("prepared.json"));
    if (const char* env = std::getenv("NHLPORT_EDITION"); env && *env) {
        has_setting = true;
        return env;
    }
    try {
        if (IsFile(file)) {
            std::ifstream in{file};
            return nlohmann::json::parse(in).value("edition", "stock");
        }
    } catch (const std::exception& e) {
        LOG_WARNING(Config, "nhlplus.json: edition unreadable, using stock: {}", e.what());
    }
    return "stock";
}

std::optional<PkgExtract::Info> ReadSfo(const fs::path& game) {
    std::ifstream in{game / "sce_sys" / "param.sfo", std::ios::binary};
    const std::vector<u8> data{std::istreambuf_iterator<char>{in}, {}};
    PkgExtract::Info info;
    // The reader doesn't check sizes, so a cut-off file is refused here.
    if (data.size() < 0x100 || !PkgExtract::ReadSfo(data, info)) {
        return std::nullopt;
    }
    return info;
}

/// Why NHL24+ can't be played with this game, or "". When in doubt it can't.
std::string CheckGame(const fs::path& eboot) {
    const auto game = eboot.parent_path();
    const auto base = ReadSfo(game);
    if (!base) {
        return "the game version is unknown";
    }
    title_id = base->title_id;
    if (!IsSupported(base->app_ver)) {
        return "game version " + base->app_ver;
    }
    // The emulator lays these over the game.
    for (const char* suffix : {"-UPDATE", "-patch"}) {
        auto update = game;
        update += suffix;
        auto archive = update;
        archive += ".zar";
        if (IsDir(update)) {
            const auto info = ReadSfo(update);
            if (!info || !IsSupported(info->app_ver)) {
                return "game version " + (info ? info->app_ver : "unknown") + " (update)";
            }
        } else if (IsFile(archive)) {
            return "a game update archive";
        }
    }
    if (base->title_id != "CUSA37933" && base->title_id != "CUSA37934") {
        return "not NHL 24";
    }
    title_id = base->title_id;
    return "";
}

/// The game version that is played: the update laid over the game wins over the base game.
std::string EffectiveVersion(const fs::path& eboot) {
    const auto game = eboot.parent_path();
    const auto base = ReadSfo(game);
    std::string version = base ? base->app_ver : "";
    for (const char* suffix : {"-UPDATE", "-patch"}) {
        auto update = game;
        update += suffix;
        if (IsDir(update)) {
            if (const auto info = ReadSfo(update)) {
                version = info->app_ver;
            }
        }
    }
    return version;
}

void Show(SDL_MessageBoxFlags kind, const char* text) {
    SDL_ShowSimpleMessageBox(kind, NHL24PLUS_TITLE, text, nullptr);
}

void CopyTree(const fs::path& from, const fs::path& to) {
    std::error_code ec;
    fs::copy(from, to, fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
    if (ec) {
        Fail(fmt::format("cannot copy {} to {}: {}", PathToUTF8String(from), PathToUTF8String(to),
                         ec.message()));
    }
}

/// Virus scanners can hold new files open for a moment, so it's tried for a while.
std::error_code TryRename(const fs::path& from, const fs::path& to) {
    std::error_code ec;
    for (int i = 0; i < 25; i++) {
        fs::rename(from, to, ec);
        if (!ec) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{100});
    }
    return ec;
}

void Rename(const fs::path& from, const fs::path& to) {
    if (const auto ec = TryRename(from, to)) {
        Fail(fmt::format("cannot rename {} to {}: {}", PathToUTF8String(from),
                         PathToUTF8String(to), ec.message()));
    }
}

void RemoveTree(const fs::path& dir) {
    std::error_code ec;
    fs::remove_all(dir, ec);
    if (ec) {
        Fail(fmt::format("cannot clear {}: {}", PathToUTF8String(dir), ec.message()));
    }
}

/// Gets a save put together in the work folder onto the disk before it replaces anything, so a
/// power cut right after can't leave empty files.
void Flush(const fs::path& dir) {
#ifdef _WIN32
    for (const auto& entry : fs::recursive_directory_iterator(dir)) {
        if (!entry.is_regular_file()) {
            continue;
        }
        const HANDLE file = CreateFileW(entry.path().c_str(), GENERIC_WRITE, FILE_SHARE_READ,
                                        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        const bool ok = file != INVALID_HANDLE_VALUE && FlushFileBuffers(file);
        if (file != INVALID_HANDLE_VALUE) {
            CloseHandle(file);
        }
        if (!ok) {
            Fail("cannot finish writing " + PathToUTF8String(entry.path()));
        }
    }
#endif
}

/// The folders of one player's NHL24+ saves. `work` is on the same drive and outside the folder
/// the game looks in: a save is put together there and then renamed into place in one go.
struct Places {
    fs::path saves;
    fs::path work;
    fs::path stock_profile;
    fs::path older_profile; // of NHL24+ on game version 1.00, when 1.60 is played

    fs::path Roster() const {
        return saves / "RosterCustom0";
    }
    fs::path Profile() const {
        return saves / "Profile0";
    }
};

/// Swaps in a finished save from the work folder; the one it replaces is kept there as <name>.old.
void SwapIn(const Places& p, const char* name) {
    const auto target = p.saves / name;
    const auto old = p.work / (std::string{name} + ".old");
    const bool replaces = IsDir(target);
    if (replaces) {
        RemoveTree(old);
        Rename(target, old);
    }
    if (const auto ec = TryRename(p.work / name, target)) {
        if (replaces) {
            Rename(old, target);
        }
        Fail(fmt::format("cannot put {} in place: {}", name, ec.message()));
    }
}

/// Finishes or clears what a start that was stopped halfway left in the work folder. Only a whole
/// save is ever called `name` there; one being put together is called <name>.part.
void Recover(const Places& p, const char* name) {
    RemoveTree(p.work / (std::string{name} + ".part"));
    if (!IsDir(p.work / name)) {
        return;
    }
    if (IsDir(p.saves / name)) {
        RemoveTree(p.work / name);
    } else {
        SwapIn(p, name);
        LOG_INFO(Config, "Edition: finished an interrupted change of {}", name);
    }
}

std::string Fingerprint(const Bytes& roster) {
    return fmt::format("{}-{:08x}", roster.size(), RosterProfile::Xxh32(roster));
}

/// Installs the shipped roster, or a newer one over an older one the player hasn't changed.
void InstallRoster(const Places& p) {
    const auto shipped = Fingerprint(ReadAll(Payload() / "DATA"));
    const auto stamp = p.work / "roster_installed.txt";
    const auto remember = [&] { WriteAll(stamp, shipped.data(), shipped.size()); };
    if (IsDir(p.Roster()) &&
        !(IsSave(p.Roster()) &&
          RosterProfile::IsWhole(ReadAll(p.Roster() / "DATA"), ReadAll(p.Roster() / "INDEX")))) {
        // Damaged, by a crash while the game saved it for example. Kept for good: it may hold the
        // player's changes.
        auto aside = p.work / "RosterCustom0.damaged";
        for (int i = 2; IsDir(aside); i++) {
            aside = p.work / fmt::format("RosterCustom0.damaged{}", i);
        }
        Rename(p.Roster(), aside);
        LOG_WARNING(Config, "Edition: damaged roster set aside as {}", PathToUTF8String(aside));
    }
    if (IsSave(p.Roster())) {
        const auto present = Fingerprint(ReadAll(p.Roster() / "DATA"));
        if (present == shipped) {
            remember();
            LOG_INFO(Config, "Edition: the NHL24+ roster is installed");
            return;
        }
        std::string installed;
        if (std::ifstream in{stamp}) {
            std::getline(in, installed);
        }
        if (present != installed) {
            LOG_INFO(Config, "Edition: the roster was changed in the game, so it is kept");
            return;
        }
    }
    const auto part = p.work / "RosterCustom0.part";
    CopyTree(Payload(), part);
    std::error_code ec;
    fs::remove(part / "nhl24.xml", ec);
    if (!IsSave(part) || Fingerprint(ReadAll(part / "DATA")) != shipped ||
        ReadAll(part / "INDEX") != ReadAll(Payload() / "INDEX")) {
        Fail("the copied roster is incomplete");
    }
    Flush(part);
    Rename(part, p.work / "RosterCustom0");
    SwapIn(p, "RosterCustom0");
    remember();
    LOG_INFO(Config, "Edition: NHL24+ roster installed ({})", shipped);
}

/// Puts a copy of `from` with other contents in place as the NHL24+ profile.
void ReplaceProfile(const Places& p, const fs::path& from, const Bytes& data, const Bytes& index) {
    const auto part = p.work / "Profile0.part";
    CopyTree(from, part);
    // Or the emulator could put its older copy back over the change.
    for (const char* name : {"sce_backup", "sce_backup_tmp", "sce_backup_old", "sce_sys/corrupted"}) {
        RemoveTree(part / name);
    }
    WriteAll(part / "DATA", data.data(), data.size());
    WriteAll(part / "INDEX", index.data(), index.size());
    if (!RosterProfile::UsesCustomSlot0(ReadAll(part / "DATA"), ReadAll(part / "INDEX"))) {
        RemoveTree(part);
        Fail("the changed profile can't be read back");
    }
    Flush(part);
    Rename(part, p.work / "Profile0");
    SwapIn(p, "Profile0");
}

/// Makes the first NHL24+ profile from a copy of `from`, which is only read.
bool TakeOverProfile(const Places& p, const fs::path& from) {
    // "corrupted" is there while the game has a save open, so also after a crash.
    if (from.empty() || !IsSave(from) || IsFile(from / "sce_sys" / "corrupted")) {
        return false;
    }
    try {
        const Bytes data = ReadAll(from / "DATA");
        const Bytes index = ReadAll(from / "INDEX");
        Bytes new_data, new_index;
        const auto result = RosterProfile::Patch(data, index, new_data, new_index);
        if (result == "already" && RosterProfile::UsesCustomSlot0(data, index)) {
            new_data = data;
            new_index = index;
        } else if (!result.empty()) {
            LOG_WARNING(Config, "Edition: profile not copied: {}", result);
            return false;
        }
        ReplaceProfile(p, from, new_data, new_index);
    } catch (const std::exception& e) {
        // The game can still make a profile of its own.
        LOG_WARNING(Config, "Edition: profile not copied: {}", e.what());
        return IsDir(p.Profile());
    }
    LOG_INFO(Config, "Edition: first start, NHL24+ profile made from a copy of {}",
             PathToUTF8String(from));
    return true;
}

/// Turns the roster on in the NHL24+ profile. A first start takes over a copy of the NHL24+ profile
/// from game version 1.00 (only on 1.60) or of the Stock profile. Returns false when there is no
/// profile yet: the game makes it.
bool ActivateRoster(const Places& p) {
    Bytes data, index, new_data, new_index;
    if (IsSave(p.Profile())) {
        data = ReadAll(p.Profile() / "DATA");
        index = ReadAll(p.Profile() / "INDEX");
        const auto result = RosterProfile::Patch(data, index, new_data, new_index);
        if (result.empty()) {
            ReplaceProfile(p, p.Profile(), new_data, new_index);
            LOG_INFO(Config, "Edition: roster turned on in the NHL24+ profile");
        } else if (result == "already") {
            LOG_INFO(Config, "Edition: the NHL24+ profile already uses a custom roster");
        } else {
            LOG_WARNING(Config, "Edition: roster not turned on: {}", result);
            Show(SDL_MESSAGEBOX_WARNING,
                 "The NHL24+ roster couldn't be turned on by itself.\n\nIn the game, open the Rosters "
                 "menu and pick the custom roster before you play or start a Franchise.");
        }
        return true;
    }
    if (IsDir(p.Profile())) {
        LOG_WARNING(Config, "Edition: the NHL24+ profile is incomplete and left as it is");
        return true;
    }
    return TakeOverProfile(p, p.older_profile) || TakeOverProfile(p, p.stock_profile);
}

void ShowMissing() {
    Show(SDL_MESSAGEBOX_WARNING,
         "The NHL24+ roster couldn't be set up, so you get the stock game this time. Your NHL24+ "
         "saves are still there.\n\nCheck that the drive isn't full. If this keeps happening, "
         "install NHL 24+ again in RecompLauncher.");
}

} // namespace

void Choose(const fs::path& eboot) {
    game_version = EffectiveVersion(eboot);
    const auto setting = ReadSetting();
    if (setting != "nhl24plus") {
        if (setting != "stock") {
            LOG_WARNING(Config, "Edition: unknown value \"{}\", using stock", setting);
        }
        LOG_INFO(Config, "Edition: {}", Describe());
        return;
    }
    why_stock = CheckGame(eboot);
    if (why_stock.starts_with("game version")) {
        Later(true, fmt::format("The NHL24+ roster and salary cap rules only work with game "
                                "versions 1.00 and 1.60. This is {}, so you get the stock game.",
                                game_version));
    }
    if (why_stock.empty()) {
        active = IsSave(Payload()) && IsFile(SharedPayload() / "nhl24.xml");
        if (active) {
            std::error_code ec;
            // Made here, so the user list doesn't offer to move old shadPS4 saves into it.
            for (const char* sub : {"savedata", "trophy", "inputs"}) {
                fs::create_directories(*HomeDir() / "1000" / sub, ec);
            }
            active = IsDir(*HomeDir() / "1000" / "savedata");
        }
        if (!active) {
            why_stock = "the roster files are missing";
            ShowMissing();
        }
    }
    LOG_INFO(Config, "Edition: {}", Describe());
}

/// Counts starts in a row that began with the first-time screens still to do, and says so in the game
/// log once it looks stuck (user/first_screens_starts.txt, removed when the screens are done).
static void CountFirstScreenStart() {
    try {
        const auto file = Common::FS::GetUserPath(Common::FS::PathType::UserDir) / "first_screens_starts.txt";
        int n = 0;
        {
            std::ifstream in{file};
            in >> n;
        }
        ++n;
        std::ofstream{file, std::ios::trunc} << n << "\n";
        Later(n >= 3, fmt::format("Edition: first-time screens still not finished after {} starts in "
                                  "a row", n));
    } catch (...) {
    }
}

void PrepareSaves() {
    if (!active) {
        return;
    }
    try {
        const auto* player = UserSettings.GetUserManager().GetUserByPlayerIndex(1);
        const auto id = std::to_string(player ? player->user_id : 1000);
        const auto user = *HomeDir() / id;
        active = false; // for the Stock folder
        const auto stock = EmulatorSettings.GetHomeDir() / id;
        active = true;
        const Places p{.saves = user / "savedata" / title_id,
                       .work = user / "nhl24plus",
                       .stock_profile = stock / "savedata" / title_id / "Profile0",
                       .older_profile = game_version == UpdateVersion
                                            ? UserFile(HomeName) / id / "savedata" / title_id /
                                                  "Profile0"
                                            : fs::path{}};
        std::error_code ec;
        fs::create_directories(p.saves, ec);
        fs::create_directories(p.work, ec);
        Recover(p, "RosterCustom0");
        Recover(p, "Profile0");
        InstallRoster(p);
        // The roster only shows in a start after the game's first-time screens.
        if (!ActivateRoster(p) ||
            (IsSave(p.Profile()) &&
             RosterProfile::IsFirstBoot(ReadAll(p.Profile() / "DATA"), ReadAll(p.Profile() / "INDEX"))
                 .value_or(false))) {
            LOG_INFO(Config, "Edition: the game has its first-time screens to go through");
            CountFirstScreenStart();
            profile_dir = p.Profile();
            waits_for_profile = true;
        }
    } catch (const std::exception& e) {
        active = false;
        why_stock = "the roster couldn't be set up";
        UserSettings.GetUserManager().CreateDefaultUsers(); // makes the Stock folders if needed
        LOG_ERROR(Config, "Edition: {}. Playing stock.", e.what());
        ShowMissing();
        return;
    }
}

namespace {

/// A player's save folder of this game that holds anything: user/<home>/<id>/savedata/<title>.
bool HasSaves(const fs::path& home) {
    std::error_code ec;
    for (fs::directory_iterator it{home, ec}, end; !ec && it != end; it.increment(ec)) {
        std::error_code sub_ec;
        const auto saves = it->path() / "savedata" / title_id;
        if (fs::is_directory(saves, sub_ec) && !fs::is_empty(saves, sub_ec)) {
            return true;
        }
    }
    return false;
}

/// Stock saves that use a custom roster (our own roster from the old launcher, or one made in the
/// game). One made on game version 1.00 crashes Franchise on 1.60, which numbers players differently.
bool StockUsesCustomRoster() {
    std::error_code ec;
    const auto home = UserFile("home");
    for (fs::directory_iterator it{home, ec}, end; !ec && it != end; it.increment(ec)) {
        const auto profile = it->path() / "savedata" / title_id / "Profile0";
        try {
            if (IsSave(profile) && RosterProfile::UsesCustomSlot0(ReadAll(profile / "DATA"),
                                                                  ReadAll(profile / "INDEX"))) {
                return true;
            }
        } catch (const std::exception&) {
        }
    }
    return false;
}

std::string TimeStamp() {
    const std::time_t now = std::time(nullptr);
    std::tm local{};
#ifdef _WIN32
    localtime_s(&local, &now);
#else
    localtime_r(&now, &local);
#endif
    char text[32];
    std::strftime(text, sizeof(text), "%Y%m%d_%H%M%S", &local);
    return text;
}

/// Keeps the newest few copies. Only folders this function made are ever looked at.
void TrimBackups(const fs::path& dir) {
    constexpr size_t Keep = 5;
    std::vector<fs::path> made;
    std::error_code ec;
    for (fs::directory_iterator it{dir, ec}, end; !ec && it != end; it.increment(ec)) {
        const auto name = PathToUTF8String(it->path().filename());
        if (it->is_directory(ec) && name.size() > 16 && name[8] == '_' && name.find("_v") != name.npos) {
            made.push_back(it->path());
        }
    }
    std::sort(made.begin(), made.end());
    for (size_t i = 0; i + Keep < made.size(); i++) {
        fs::remove_all(made[i], ec);
    }
}

} // namespace

void CheckSaves() {
    if (game_version.empty() || title_id.empty()) {
        return; // no game here: the start says so by itself
    }
    try {
        const auto stamp = UserFile("saves_version.txt");
        const std::array<fs::path, 3> homes{UserFile("home"), UserFile(HomeName),
                                            UserFile(HomeName160)};
        const bool saves = std::ranges::any_of(homes, HasSaves);
        std::string old;
        if (std::ifstream in{stamp}) {
            std::getline(in, old);
            while (!old.empty() && (old.back() == '\r' || old.back() == ' ')) {
                old.pop_back();
            }
        }
        if (old.empty() && saves) {
            old = BaseVersion; // saves from before this was written: made on the base game
        }
        if (old == game_version) {
            return;
        }
        if (!old.empty()) {
            Later(true, fmt::format("Game version changed from {} to {}", old, game_version));
        }
        if (saves) {
            // A copy first, so nothing can be lost by a game that reads its saves differently.
            const auto root = UserFile("save_backups");
            const auto dest = root / fmt::format("{}_v{}_to_v{}", TimeStamp(), old, game_version);
            const auto part = root / "copy.part";
            std::error_code ec;
            fs::remove_all(part, ec);
            fs::create_directories(part, ec);
            for (const auto& home : homes) {
                if (IsDir(home)) {
                    CopyTree(home, part / home.filename());
                }
            }
            Rename(part, dest);
            Later(false, fmt::format("Saves copied to {}", PathToUTF8String(dest)));
            TrimBackups(root);
        }
        const auto temp = UserFile("saves_version.txt.tmp");
        WriteAll(temp, game_version.data(), game_version.size());
        Rename(temp, stamp);
        if (game_version != BaseVersion && saves && StockUsesCustomRoster()) {
            Later(true, fmt::format("The Stock saves use a custom roster, which can crash Franchise "
                                    "on game version {}", game_version));
            if (active) {
                return; // NHL24+ has saves and a roster of its own for this version
            }
            Show(SDL_MESSAGEBOX_WARNING,
                 fmt::format("Your Stock saves use a custom roster made for game version 1.00. On this "
                             "game version ({}) that can crash when you start or load a "
                             "Franchise.\n\nA copy of all your saves was made in the save_backups "
                             "folder, and nothing was changed or deleted.\n\nIf the game crashes, "
                             "set the game up again in RecompLauncher and tick \"Remove the 1.60 "
                             "update\" to go back to 1.00.",
                             game_version)
                     .c_str());
        }
    } catch (const std::exception& e) {
        // Not written, so the next start tries again. The game still starts.
        Later(true, fmt::format("Save copy before a game version change failed: {}", e.what()));
    }
}

void LogPending() {
    for (const auto& [warning, text] : pending_log) {
        if (warning) {
            LOG_WARNING(Config, "{}", text);
        } else {
            LOG_INFO(Config, "{}", text);
        }
    }
    pending_log.clear();
}

void OnSaveOpened(std::string_view dir_name) {
    open_saves++;
    PcInfo::SaveOpened(dir_name);
}

void OnSaveClosed(std::string_view dir_name) {
    open_saves--;
    last_save_ms = NowMs();
    PcInfo::SaveClosed(dir_name);
    if (dir_name != "Profile0" || !waits_for_profile) {
        return;
    }
    try {
        if (RosterProfile::IsFirstBoot(ReadAll(profile_dir / "DATA"), ReadAll(profile_dir / "INDEX"))
                .value_or(true)) {
            return;
        }
    } catch (const std::exception&) {
        return;
    }
    if (!waits_for_profile.exchange(false)) {
        return;
    }
    std::error_code ec;
    fs::remove(Common::FS::GetUserPath(Common::FS::PathType::UserDir) / "first_screens_starts.txt", ec);
    PcInfo::Milestone("Edition: first-time screens done, offering a restart");
    // On its own thread, so the game can finish what it's doing.
    std::thread{[] {
#ifdef _WIN32
        const bool hosted = RestartHost::IsHosted();
        const bool restart = RestartHost::Ask(
            L"NHL24+ is almost ready",
            hosted ? L"Restart the game now to use the '27 rosters.\n\nOr keep playing, and pick the "
                     L"NHL24+ roster yourself in the game's Rosters menu."
                   : L"Close the game and press Play again to use the '27 rosters.\n\nOr keep playing, "
                     L"and pick the NHL24+ roster yourself in the game's Rosters menu.",
            hosted ? L"Restart game" : L"Close game", L"I'll pick it myself");
        if (!restart) {
            LOG_INFO(Config, "Edition: the player picks the roster in the game, no restart");
            return;
        }
        LOG_INFO(Config, "Edition: {} to load the roster", hosted ? "restarting" : "closing");
        AllowSetForegroundWindow(ASFW_ANY); // the new window comes to the front
        restarts = hosted;
#else
        Show(SDL_MESSAGEBOX_INFORMATION,
             "NHL24+ is almost ready. Click OK to close the game, then start it again to use the "
             "'27 rosters.");
#endif
        // The game runs on behind the message. Not while it's saving.
        for (int i = 0; i < 150 && (open_saves > 0 || NowMs() - last_save_ms < 2000); i++) {
            std::this_thread::sleep_for(std::chrono::milliseconds{100});
        }
        SDL_Event event{};
        event.type = SDL_EVENT_QUIT;
        SDL_PushEvent(&event);
    }}.detach();
}

bool MayNeedRestart() {
    return waits_for_profile;
}

int ExitCode() {
#ifdef _WIN32
    return restarts ? RestartHost::RestartCode : 0;
#else
    return 0;
#endif
}

bool IsNhl24Plus() {
    return active;
}

std::optional<fs::path> HomeDir() {
    if (!active) {
        return std::nullopt;
    }
    return UserFile(game_version == UpdateVersion ? HomeName160 : HomeName);
}

std::optional<fs::path> PatchFile() {
    if (!active) {
        return std::nullopt;
    }
    return SharedPayload() / "nhl24.xml";
}

bool SkipsPatch(const std::string& name) {
    if (active || !has_setting) {
        return false;
    }
    for (const char* item : {"(item 40)", "(item 42)", "(item 44)"}) {
        if (name.find(item) != name.npos) {
            return true;
        }
    }
    return false;
}

std::string Describe() {
    if (active) {
        return fmt::format("NHL24+ (saves in user/{})",
                           game_version == UpdateVersion ? HomeName160 : HomeName);
    }
    return why_stock.empty() ? "stock" : "stock, though NHL24+ is selected: " + why_stock;
}

} // namespace Edition
