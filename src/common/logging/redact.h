// nhl24plus: log redaction. Replaces the Windows profile folder and user name, and the user name in
// Linux home folders (Z:\\home\\<name> under Wine/Proton), with <user> so a log
// can be sent as is. Used by the log file sink (every line) and the crash text file.
#pragma once

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

namespace Common::Log {

class Redactor {
public:
    static const Redactor& Instance() {
        static const Redactor r;
        return r;
    }

    /// Returns true when the text changed (out then holds the new text). Lines with nothing to
    /// replace cost one scan and no allocation.
    bool Apply(std::string_view in, std::string& out) const {
        bool changed = ApplyNames(in, out);
        // Each further pass only copies when it finds something.
        for (const auto pass : {&Redactor::ApplyHomes, &Redactor::ApplyEmails}) {
            std::string next;
            if (pass(changed ? std::string_view{out} : in, next)) {
                out = std::move(next);
                changed = true;
            }
        }
        return changed;
    }

    std::string Apply(const std::string& in) const {
        std::string out;
        return Apply(std::string_view{in}, out) ? out : in;
    }

private:
    static bool IsLocalChar(char c) {
        return IsAlnum(c) || c == '.' || c == '_' || c == '%' || c == '+' || c == '-';
    }
    static bool IsDomainChar(char c) {
        return IsAlnum(c) || c == '.' || c == '-';
    }

    static bool IsSep(char c) {
        return c == '\\' || c == '/';
    }

    /// Whether `in` up to `end` (a separator run not included) ends where a full path can begin: at
    /// the start, after a drive ("Z:"), a space, a quote and so on, or after Wine's "\\?\unix". Not
    /// inside a longer path: our own user\home\1000 (save folders) must stay readable.
    static bool AtRoot(std::string_view in, size_t end) {
        if (end >= 5 && in.substr(end - 4, 4) == "unix" && IsSep(in[end - 5])) {
            return true;
        }
        return end == 0 || std::string_view{" \t\r\n:\"'`=([{,;|"}.find(in[end - 1]) != std::string_view::npos;
    }

    /// Replaces the user name in Linux paths: /home/<name>, /var/home/<name>, and drives mounted at
    /// /run/media/<name> or /media/<name>, with either kind of slash (Wine shows Z:\home\<name>).
    static bool ApplyHomes(std::string_view in, std::string& out) {
        bool changed = false;
        size_t copied = 0;
        for (size_t i = 1; i < in.size(); ++i) {
            if (!IsSep(in[i - 1]) || (in[i] != 'h' && in[i] != 'm')) {
                continue;
            }
            const std::string_view dir = in[i] == 'h' ? "home" : "media";
            size_t b = i + dir.size();
            if (in.substr(i, dir.size()) != dir || b >= in.size() || !IsSep(in[b])) {
                continue;
            }
            // The folder it may be in: /var/home, /run/media.
            size_t root = i;
            while (root > 0 && IsSep(in[root - 1])) {
                --root;
            }
            const std::string_view parent = in[i] == 'h' ? "var" : "run";
            if (!AtRoot(in, root) && root > parent.size() &&
                in.substr(root - parent.size(), parent.size()) == parent &&
                IsSep(in[root - parent.size() - 1])) {
                root -= parent.size();
                while (root > 0 && IsSep(in[root - 1])) {
                    --root;
                }
            }
            if (!AtRoot(in, root)) {
                continue;
            }
            while (b < in.size() && IsSep(in[b])) {
                ++b; // more than one in JSON text
            }
            size_t e = b;
            while (e < in.size() && (IsLocalChar(in[e]) || in[e] == '@' || in[e] == '$')) {
                ++e;
            }
            if (e == b) {
                continue; // nothing there, or already <user>
            }
            out.append(in.substr(copied, b - copied));
            out += "<user>";
            copied = e;
            changed = true;
            i = e;
        }
        if (changed) {
            out.append(in.substr(copied));
        }
        return changed;
    }

    /// Replaces things that look like name@host.tld with <email>.
    static bool ApplyEmails(std::string_view in, std::string& out) {
        bool changed = false;
        size_t copied = 0;
        size_t at = in.find('@');
        while (at != std::string_view::npos) {
            size_t b = at;
            while (b > copied && IsLocalChar(in[b - 1])) {
                --b;
            }
            size_t e = at + 1;
            while (e < in.size() && IsDomainChar(in[e])) {
                ++e;
            }
            while (e > at + 1 && in[e - 1] == '.') {
                --e; // a full stop ending a sentence
            }
            const auto domain = in.substr(at + 1, e - at - 1);
            const auto dot = domain.rfind('.');
            if (b < at && dot != std::string_view::npos && dot > 0 && domain.size() - dot - 1 >= 2) {
                out.append(in.substr(copied, b - copied));
                out += "<email>";
                copied = e;
                changed = true;
            }
            at = in.find('@', std::max(e, at + 1));
        }
        if (changed) {
            out.append(in.substr(copied));
        }
        return changed;
    }

    bool ApplyNames(std::string_view in, std::string& out) const {
        if (profiles.empty() && name.empty()) {
            return false;
        }
        bool changed = false;
        size_t copied = 0;
        size_t i = 0;
        const size_t n = in.size();
        while (i < n) {
            size_t len = 0;
            for (const auto& p : profiles) {
                if (MatchAt(in, i, p)) {
                    len = p.size();
                    break;
                }
            }
            if (len == 0 && !name.empty() && i > 0 && (in[i - 1] == '\\' || in[i - 1] == '/') &&
                MatchAt(in, i, name) && !IsAlnum(i + name.size() < n ? in[i + name.size()] : ' ')) {
                len = name.size();
            }
            if (len) {
                if (!changed) {
                    out.clear();
                    changed = true;
                }
                out.append(in.substr(copied, i - copied));
                out += "<user>";
                i += len;
                copied = i;
            } else {
                ++i;
            }
        }
        if (changed) {
            out.append(in.substr(copied));
        }
        return changed;
    }

    Redactor() {
#ifdef _WIN32
        try {
            wchar_t buf[MAX_PATH * 2]{};
            if (const DWORD n = GetEnvironmentVariableW(L"USERPROFILE", buf, MAX_PATH * 2);
                n > 0 && n < MAX_PATH * 2) {
                auto p = ToUtf8(buf);
                if (p.size() > 3) {
                    profiles.push_back(p);
                    std::string slash = p;
                    for (auto& ch : slash) {
                        if (ch == '\\') {
                            ch = '/';
                        }
                    }
                    profiles.push_back(slash);
                }
            }
            // The short (8.3) spelling of the profile folder, e.g. C:\\Users\\RYAN~1.
            if (const DWORD n = GetEnvironmentVariableW(L"USERPROFILE", buf, MAX_PATH * 2);
                n > 0 && n < MAX_PATH * 2) {
                wchar_t shortp[MAX_PATH * 2]{};
                const DWORD m = GetShortPathNameW(buf, shortp, MAX_PATH * 2);
                if (m > 3 && m < MAX_PATH * 2) {
                    auto sp = ToUtf8(shortp);
                    if (!sp.empty() && (profiles.empty() || sp != profiles[0])) {
                        profiles.push_back(sp);
                        std::string slash = sp;
                        for (auto& ch : slash) {
                            if (ch == '\\') {
                                ch = '/';
                            }
                        }
                        profiles.push_back(slash);
                    }
                }
            }
            wchar_t user[256]{};
            DWORD size = 256;
            if (GetUserNameW(user, &size) && size > 1) {
                name = ToUtf8(user);
                if (name.size() < 2) {
                    name.clear();
                }
            }
        } catch (...) {
            profiles.clear();
            name.clear();
        }
#endif
    }

#ifdef _WIN32
    static std::string ToUtf8(const wchar_t* w) {
        const int len = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
        if (len <= 1) {
            return {};
        }
        std::string s(len - 1, '\0');
        WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), len, nullptr, nullptr);
        return s;
    }
#endif

    static bool IsAlnum(char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
               (static_cast<unsigned char>(c) >= 0x80);
    }

    static char Lower(char c) {
        return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : c;
    }

    static bool MatchAt(std::string_view s, size_t pos, const std::string& needle) {
        if (pos + needle.size() > s.size()) {
            return false;
        }
        for (size_t k = 0; k < needle.size(); ++k) {
            if (Lower(s[pos + k]) != Lower(needle[k])) {
                return false;
            }
        }
        return true;
    }

    std::vector<std::string> profiles;
    std::string name;
};

} // namespace Common::Log
