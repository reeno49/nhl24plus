// nhl24plus: PC-info block at the top of the game log. Lines go through the normal log, so the
// user-name redaction in the log file sink covers them.
#include "core/pc_info.h"

#include <atomic>
#include <chrono>
#include <ctime>
#include <mutex>
#include <set>
#include <thread>
#include <exception>
#include <filesystem>
#include <fstream>
#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "common/logging/log.h"
#include "common/path_util.h"
#include "common/port_version.h"
#include "core/edition.h"

#ifdef _WIN32
#include <windows.h>
#include <hidsdi.h>
#pragma comment(lib, "hid.lib")
#endif

namespace PcInfo {

namespace {

const auto g_run_start = std::chrono::steady_clock::now(); // set when the program starts
std::mutex g_mutex;
std::set<std::string> g_hang_files;
std::atomic<int> g_profile_gen{0};
std::atomic<bool> g_profile_open{false};
bool g_wine = false;

std::string Clock(std::chrono::seconds s) {
    const auto t = s.count();
    return fmt::format("{:02}:{:02}:{:02}", t / 3600, (t / 60) % 60, t % 60);
}

std::string RunTime() {
    return Clock(std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::steady_clock::now() - g_run_start));
}

template <typename F>
std::string Safe(F&& f) {
    try {
        auto s = f();
        return s.empty() ? std::string{"unknown"} : std::string{s};
    } catch (...) {
        return "unknown";
    }
}

#ifdef _WIN32
std::string Utf8(const wchar_t* w) {
    const int len = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (len <= 1) {
        return {};
    }
    std::string s(len - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), len, nullptr, nullptr);
    return s;
}

std::wstring RegString(HKEY root, const wchar_t* key, const wchar_t* value) {
    wchar_t buf[512]{};
    DWORD size = sizeof(buf) - sizeof(wchar_t);
    if (RegGetValueW(root, key, value, RRF_RT_REG_SZ, nullptr, buf, &size) != ERROR_SUCCESS) {
        return {};
    }
    return buf;
}

/// Wine and Proton add wine_get_version to ntdll.dll; Windows doesn't have it.
std::string WineVersion() {
    using Fn = const char*(__cdecl*)();
    const auto fn = reinterpret_cast<Fn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version"));
    return fn ? std::string{fn()} : std::string{};
}

std::string WindowsVersion() {
    using Fn = LONG(WINAPI*)(OSVERSIONINFOW*);
    const auto fn = reinterpret_cast<Fn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion"));
    OSVERSIONINFOW v{sizeof(v)};
    if (!fn || fn(&v) != 0) {
        return {};
    }
    auto text = fmt::format("Windows {}.{} build {}", v.dwMajorVersion, v.dwMinorVersion,
                            v.dwBuildNumber);
    if (const auto disp = RegString(HKEY_LOCAL_MACHINE,
                                    L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion",
                                    L"DisplayVersion");
        !disp.empty()) {
        text += " (" + Utf8(disp.c_str()) + ")";
    }
    return text;
}

std::string Cpu() {
    auto name = Utf8(RegString(HKEY_LOCAL_MACHINE,
                               L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0",
                               L"ProcessorNameString")
                         .c_str());
    SYSTEM_INFO si;
    GetNativeSystemInfo(&si);
    return fmt::format("{}, {} logical cores", name.empty() ? "unknown" : name,
                       si.dwNumberOfProcessors);
}

std::string Ram() {
    MEMORYSTATUSEX m{sizeof(m)};
    if (!GlobalMemoryStatusEx(&m)) {
        return {};
    }
    return fmt::format("{:.1f} GB", m.ullTotalPhys / 1073741824.0);
}

std::string Gpus() {
    std::string out;
    DISPLAY_DEVICEW d{sizeof(d)};
    for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &d, 0) && i < 16; ++i, d.cb = sizeof(d)) {
        if (d.StateFlags & DISPLAY_DEVICE_MIRRORING_DRIVER) {
            continue;
        }
        std::string driver = "unknown";
        // DeviceKey looks like \Registry\Machine\System\CurrentControlSet\Control\Video\...
        std::wstring key = d.DeviceKey;
        if (const auto pos = key.find(L"\\System\\"); pos != std::wstring::npos) {
            const auto sub = key.substr(pos + 1);
            if (const auto v = RegString(HKEY_LOCAL_MACHINE, sub.c_str(), L"DriverVersion");
                !v.empty()) {
                driver = Utf8(v.c_str());
            }
        }
        const auto line = fmt::format("{} (driver {})", Utf8(d.DeviceString), driver);
        if (out.find(line) == std::string::npos) {
            out += (out.empty() ? "" : "; ") + line;
        }
    }
    return out;
}

std::string Controllers() {
    UINT count = 0;
    if (GetRawInputDeviceList(nullptr, &count, sizeof(RAWINPUTDEVICELIST)) == static_cast<UINT>(-1) ||
        count == 0) {
        return "none seen";
    }
    std::vector<RAWINPUTDEVICELIST> list(count);
    if (GetRawInputDeviceList(list.data(), &count, sizeof(RAWINPUTDEVICELIST)) ==
        static_cast<UINT>(-1)) {
        return {};
    }
    std::string out;
    for (UINT i = 0; i < count; ++i) {
        if (list[i].dwType != RIM_TYPEHID) {
            continue;
        }
        RID_DEVICE_INFO info{sizeof(RID_DEVICE_INFO)};
        UINT size = sizeof(info);
        if (GetRawInputDeviceInfoW(list[i].hDevice, RIDI_DEVICEINFO, &info, &size) ==
                static_cast<UINT>(-1) ||
            info.hid.usUsagePage != 1 || (info.hid.usUsage != 4 && info.hid.usUsage != 5)) {
            continue;
        }
        UINT chars = 0;
        GetRawInputDeviceInfoW(list[i].hDevice, RIDI_DEVICENAME, nullptr, &chars);
        std::wstring path(chars, L'\0');
        std::string name = fmt::format("controller {:04X}:{:04X}", info.hid.dwVendorId,
                                       info.hid.dwProductId);
        if (chars > 1 && GetRawInputDeviceInfoW(list[i].hDevice, RIDI_DEVICENAME, path.data(),
                                                 &chars) != static_cast<UINT>(-1)) {
            const HANDLE h = CreateFileW(path.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                         nullptr, OPEN_EXISTING, 0, nullptr);
            if (h != INVALID_HANDLE_VALUE) {
                wchar_t prod[128]{};
                if (HidD_GetProductString(h, prod, sizeof(prod) - sizeof(wchar_t)) && prod[0]) {
                    name = fmt::format("{} ({:04X}:{:04X})", Utf8(prod), info.hid.dwVendorId,
                                       info.hid.dwProductId);
                }
                CloseHandle(h);
            }
        }
        out += (out.empty() ? "" : "; ") + name;
    }
    return out.empty() ? "none seen" : out;
}
#endif

std::string InstallPathType() {
    namespace fs = std::filesystem;
    const auto exe = Common::FS::GetExecutableDirectory();
    const auto s = Common::FS::PathToUTF8String(exe);
    std::string lower = s;
    for (auto& c : lower) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    std::string kinds = "portable folder";
    if (lower.find("onedrive") != std::string::npos) {
        kinds += ", inside OneDrive";
    }
    if (lower.rfind("\\\\", 0) == 0) {
        kinds += ", network share";
    }
    if (lower.find("\\program files") != std::string::npos) {
        kinds += ", inside Program Files";
    }
    if (lower.find("\\windowsapps") != std::string::npos) {
        kinds += ", inside WindowsApps";
    }
    if (s.size() > 150) {
        kinds += fmt::format(", long path ({} characters)", s.size());
    }
    for (unsigned char c : s) {
        if (c >= 0x80) {
            kinds += ", non-ASCII characters in path";
            break;
        }
    }
    return kinds;
}

/// Distinct *_hang.st.dat names in the previous run's log (shad_log.old.log). Skipped for a big log
/// so the start never waits.
std::string PreviousHangs() {
    namespace fs = std::filesystem;
    const auto path = Common::FS::GetUserPath(Common::FS::PathType::LogDir) / "shad_log.old.log";
    std::error_code ec;
    const auto size = fs::file_size(path, ec);
    if (ec) {
        return "no previous log";
    }
    if (size > (64u << 20)) {
        return "not counted (previous log is big)";
    }
    std::ifstream in{path};
    std::set<std::string> names;
    std::string line;
    while (std::getline(in, line)) {
        const auto pos = line.find("_hang.st.dat");
        if (pos == std::string::npos) {
            continue;
        }
        const auto start = line.rfind('/', pos);
        names.insert(line.substr(start == std::string::npos ? 0 : start + 1, pos - (start == std::string::npos ? 0 : start + 1)));
    }
    return std::to_string(names.size());
}

std::string JsonLine(const std::filesystem::path& path) {
    std::ifstream in{path};
    if (!in) {
        return "(file not found)";
    }
    const auto j = nlohmann::json::parse(in, nullptr, false);
    if (j.is_discarded()) {
        return "(unreadable)";
    }
    auto s = j.dump();
    if (s.size() > 3000) {
        s.resize(3000);
        s += "...";
    }
    return s;
}

} // namespace

void WriteHeader(const std::string& game_app_ver, const std::string& game_id) {
    const auto start = std::chrono::steady_clock::now();
    const auto user = Common::FS::GetUserPath(Common::FS::PathType::UserDir);
    LOG_INFO(Config, "==== NHL 24+ PC info (safe to send: your Windows user name is replaced) ====");
    LOG_INFO(Config, "Version: {}", NHL24PLUS_FULL_TITLE);
    LOG_INFO(Config, "Game: {} APP_VER {}", game_id.empty() ? "unknown" : game_id,
             game_app_ver.empty() ? "unknown" : game_app_ver);
    LOG_INFO(Config, "Edition: {}", Safe([] { return Edition::Describe(); }));
    Edition::LogPending();
#ifdef _WIN32
    const auto wine = WineVersion();
    g_wine = !wine.empty();
    if (g_wine) {
        LOG_INFO(Config, "Running under Wine/Proton {} (Linux or Steam Deck); it reports itself as: {}",
                 wine, Safe(WindowsVersion));
    } else {
        LOG_INFO(Config, "Windows: {}", Safe(WindowsVersion));
    }
    LOG_INFO(Config, "CPU: {}", Safe(Cpu));
    LOG_INFO(Config, "RAM: {}", Safe(Ram));
    LOG_INFO(Config, "Graphics card(s): {}", Safe(Gpus));
    {
        auto pads = Safe(Controllers);
        if (g_wine && pads == "none seen") {
            pads = "unknown under Wine/Proton (the game may still see one)";
        }
        LOG_INFO(Config, "Controllers: {}", pads);
    }
#endif
    LOG_INFO(Config, "Hang reports in the previous run's log: {}", Safe(PreviousHangs));
    LOG_INFO(Config, "Vulkan: version and device lines follow further down in this log");
    LOG_INFO(Config, "Install: {}", Safe(InstallPathType));
    LOG_INFO(Config, "Settings user/nhlplus.json: {}", Safe([&] { return JsonLine(user / "nhlplus.json"); }));
    LOG_INFO(Config, "Settings user/config.json: {}", Safe([&] { return JsonLine(user / "config.json"); }));
    LOG_INFO(Config, "==== end of PC info ({} ms) ====",
             std::chrono::duration_cast<std::chrono::milliseconds>(
                 std::chrono::steady_clock::now() - start)
                 .count());
}

void Milestone(std::string_view text) {
    const auto now = std::time(nullptr);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &now);
#else
    localtime_r(&now, &tm);
#endif
    LOG_INFO(Config, "[run {} | {:02}:{:02}:{:02}] {}", RunTime(), tm.tm_hour, tm.tm_min, tm.tm_sec,
             text);
}

void NoteHang(std::string_view guest_path) {
    size_t count;
    {
        std::scoped_lock l{g_mutex};
        if (!g_hang_files.insert(std::string{guest_path}).second) {
            return;
        }
        count = g_hang_files.size();
    }
    Milestone(fmt::format("Hang report file created (number {} this run): {}", count, guest_path));
}

void LogRunEnd() {
    size_t count;
    {
        std::scoped_lock l{g_mutex};
        count = g_hang_files.size();
    }
    Milestone(fmt::format("Game closed. This run lasted {}. Hang reports this run: {}.", RunTime(),
                          count));
}

void SaveOpened(std::string_view dir_name) {
    Milestone(fmt::format("Save opened: {}", dir_name));
    if (dir_name != "Profile0") {
        return;
    }
    g_profile_open = true;
    const int gen = ++g_profile_gen;
    std::thread{[gen] {
        // Wakes every 5 s, only while a profile is open: a profile open for long means the game is
        // stuck loading it (seen on Wine/Proton).
        int waited = 0;
        int next = 30;
        while (g_profile_gen == gen && g_profile_open) {
            std::this_thread::sleep_for(std::chrono::seconds(5));
            waited += 5;
            if (g_profile_gen != gen || !g_profile_open) {
                return;
            }
            if (waited >= next) {
                LOG_WARNING(Config, "[run {}] Still loading the profile after {} seconds (Profile0 "
                                    "is still open)", RunTime(), waited);
                next += 120;
            }
        }
    }}.detach();
}

void SaveClosed(std::string_view dir_name) {
    if (dir_name == "Profile0") {
        g_profile_open = false;
    }
    Milestone(fmt::format("Save closed: {}", dir_name));
}

} // namespace PcInfo
