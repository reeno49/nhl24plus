// nhl24plus: log redaction. Replaces the Windows profile folder and user name with <user> so a log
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
        const bool names_changed = ApplyNames(in, out);
        if (in.find('@') == std::string_view::npos) {
            return names_changed;
        }
        // Email addresses too (a second pass, only for lines that have an '@').
        const std::string_view cur = names_changed ? std::string_view{out} : in;
        std::string mailed;
        if (!ApplyEmails(cur, mailed)) {
            return names_changed;
        }
        out = std::move(mailed);
        return true;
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
