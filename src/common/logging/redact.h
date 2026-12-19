// nhl24plus: log redaction. Replaces the Windows profile folder and user name with <user> so a log
// can be sent as is. Used by the log file sink (every line) and the crash text file.
#pragma once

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

    std::string Apply(const std::string& in) const {
        std::string out;
        return Apply(std::string_view{in}, out) ? out : in;
    }

private:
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
