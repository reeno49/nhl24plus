// SPDX-FileCopyrightText: Copyright 2026 NHL 24+
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <bit>
#include <cstring>
#include <stdexcept>
#include <string_view>
#include <unordered_map>
#include "core/roster_profile.h"

namespace RosterProfile {

namespace {

using std::size_t;
using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using s64 = std::int64_t;

void Need(const Bytes& d, size_t at, size_t len) {
    if (at > d.size() || len > d.size() - at) {
        throw std::out_of_range("cut off");
    }
}

template <typename T>
T Read(const Bytes& d, size_t at) {
    Need(d, at, sizeof(T));
    T value;
    std::memcpy(&value, d.data() + at, sizeof(T));
    return value;
}

template <typename T>
void Write(Bytes& d, size_t at, T value) {
    Need(d, at, sizeof(T));
    std::memcpy(d.data() + at, &value, sizeof(T));
}

template <typename T>
void Append(Bytes& d, T value) {
    const size_t at = d.size();
    d.resize(at + sizeof(T));
    std::memcpy(d.data() + at, &value, sizeof(T));
}

void Append(Bytes& to, const Bytes& from, size_t at, size_t len) {
    Need(from, at, len);
    to.insert(to.end(), from.begin() + at, from.begin() + at + len);
}

void Lz4Decode(const Bytes& src, size_t i, size_t end, Bytes& out) {
    const auto byte = [&](size_t at) { return Read<u8>(src, at); };
    const auto length = [&](u32 nibble) {
        size_t n = nibble;
        if (nibble == 15) {
            u8 b;
            do {
                b = byte(i++);
                n += b;
            } while (b == 255);
        }
        return n;
    };
    while (i < end) {
        const u8 token = byte(i++);
        const size_t literals = length(token >> 4);
        Append(out, src, i, literals);
        i += literals;
        if (i >= end) {
            break;
        }
        const size_t offset = Read<std::uint16_t>(src, i);
        i += 2;
        const size_t match = length(token & 15) + 4;
        if (offset == 0 || offset > out.size()) {
            throw std::runtime_error("bad LZ4 offset");
        }
        for (size_t k = 0; k < match; k++) {
            out.push_back(out[out.size() - offset]);
        }
    }
}

void Lz4Emit(Bytes& out, const Bytes& src, size_t from, size_t to, size_t offset, size_t match) {
    const auto length = [&](size_t n) {
        if (n >= 15) {
            for (n -= 15; n >= 255; n -= 255) {
                out.push_back(255);
            }
            out.push_back(static_cast<u8>(n));
        }
    };
    const size_t literals = to - from;
    size_t token = std::min<size_t>(literals, 15) << 4;
    if (match > 0) {
        token |= std::min<size_t>(match - 4, 15);
    }
    out.push_back(static_cast<u8>(token));
    length(literals);
    Append(out, src, from, literals);
    if (match > 0) {
        out.push_back(static_cast<u8>(offset & 255));
        out.push_back(static_cast<u8>(offset >> 8));
        length(match - 4);
    }
}

Bytes Lz4Compress(const Bytes& src) {
    Bytes out;
    std::unordered_map<u32, size_t> seen;
    const size_t n = src.size(); // always a whole 64 KB block
    size_t i = 0, anchor = 0;
    while (i + 12 < n) {
        const auto [entry, is_new] = seen.try_emplace(Read<u32>(src, i), i);
        const size_t candidate = entry->second;
        entry->second = i;
        if (!is_new && i - candidate <= 65535) {
            const size_t longest = n - 5 - i;
            size_t match = 4;
            while (match < longest && src[candidate + match] == src[i + match]) {
                match++;
            }
            Lz4Emit(out, src, anchor, i, i - candidate, match);
            i += match;
            anchor = i;
        } else {
            i++;
        }
    }
    Lz4Emit(out, src, anchor, n, 0, 0);
    return out;
}

struct Segment {
    s64 start, end;
};
struct Entry {
    size_t name_at; // in the index
    s64 size;
    std::vector<Segment> segments;
};

/// Rewrites a save whose files are stored in pieces as one piece each. "" when done or not needed.
std::string Compact(Bytes& data, Bytes& index) {
    std::vector<Entry> entries;
    size_t pos = 0;
    bool fragmented = false;
    while (pos + 48 <= index.size()) {
        const s64 count = Read<s64>(index, pos + 32);
        const s64 size = Read<s64>(index, pos + 40);
        if (count < 1 || count > 64 || pos + 48 + 32 * static_cast<size_t>(count) > index.size()) {
            return "unrecognised save index";
        }
        Entry entry{pos, size, {}};
        s64 total = 0;
        for (s64 k = 0; k < count; k++) {
            const Segment s{Read<s64>(index, pos + 48 + 32 * k), Read<s64>(index, pos + 56 + 32 * k)};
            if (s.start < 0 || s.end < s.start || s.end > static_cast<s64>(data.size())) {
                return "save index points outside the data";
            }
            entry.segments.push_back(s);
            total += s.end - s.start;
        }
        if (total != size) {
            return "save index sizes don't add up";
        }
        fragmented |= count > 1;
        entries.push_back(std::move(entry));
        pos += 48 + 32 * static_cast<size_t>(count);
    }
    if (pos != index.size()) {
        return "unrecognised save index";
    }
    if (!fragmented) {
        return "";
    }
    std::ranges::stable_sort(entries, {}, [](const Entry& e) { return e.segments[0].start; });
    Bytes new_data, new_index;
    for (const auto& entry : entries) {
        const s64 start = static_cast<s64>(new_data.size());
        for (const auto& s : entry.segments) {
            Append(new_data, data, static_cast<size_t>(s.start), static_cast<size_t>(s.end - s.start));
        }
        Append(new_index, index, entry.name_at, 32);
        Append<s64>(new_index, 1);
        Append<s64>(new_index, entry.size);
        Append<s64>(new_index, start);
        Append<s64>(new_index, static_cast<s64>(new_data.size()));
        new_index.resize(new_index.size() + 16);
    }
    data = std::move(new_data);
    index = std::move(new_index);
    return "";
}

struct Block {
    size_t at;
    size_t size;
    bool stored;
};
struct Profile {
    std::vector<Block> blocks;
    size_t trailer_at = 0;
    Bytes text;
};

/// Opens the LZ4 frame that starts the data. "" when its length and checksum are right.
std::string Open(const Bytes& data, Profile& p) {
    if (data.size() < 80 || data[52] != 1 || data[53] != 0x04 || data[54] != 0x22 ||
        data[55] != 0x4d || data[56] != 0x18) {
        return "unrecognised profile format";
    }
    if (data[57] != 0x64 || data[58] != 0x40) {
        return "unsupported profile compression";
    }
    size_t pos = 60;
    while (const u32 size = Read<u32>(data, pos)) {
        p.blocks.push_back({pos, size & 0x7fffffff, (size & 0x80000000) != 0});
        pos += 4 + static_cast<size_t>(size & 0x7fffffff);
    }
    const size_t checksum_at = pos + 4;
    p.trailer_at = checksum_at + 4;
    for (const auto& block : p.blocks) {
        if (block.stored) {
            Append(p.text, data, block.at + 4, block.size);
        } else {
            Lz4Decode(data, block.at + 4, block.at + 4 + block.size, p.text);
        }
    }
    if (Xxh32(p.text) != Read<u32>(data, checksum_at)) {
        return "profile checksum mismatch (damaged profile)";
    }
    if (Read<u32>(data, p.trailer_at) != static_cast<u32>(p.text.size())) {
        return "profile length mismatch (damaged profile)";
    }
    return "";
}

std::string_view AsText(const Bytes& b) {
    return {reinterpret_cast<const char*>(b.data()), b.size()};
}

} // namespace

u32 Xxh32(const Bytes& d) {
    constexpr u32 P1 = 2654435761u, P2 = 2246822519u, P3 = 3266489917u, P4 = 668265263u,
                  P5 = 374761393u;
    const size_t len = d.size();
    size_t i = 0;
    u32 h = P5;
    if (len >= 16) {
        u32 v[4] = {P1 + P2, P2, 0, 0u - P1};
        for (; i + 16 <= len; i += 16) {
            for (size_t k = 0; k < 4; k++) {
                v[k] = std::rotl(v[k] + Read<u32>(d, i + 4 * k) * P2, 13) * P1;
            }
        }
        h = std::rotl(v[0], 1) + std::rotl(v[1], 7) + std::rotl(v[2], 12) + std::rotl(v[3], 18);
    }
    h += static_cast<u32>(len);
    for (; i + 4 <= len; i += 4) {
        h = std::rotl(h + Read<u32>(d, i) * P3, 17) * P4;
    }
    for (; i < len; i++) {
        h = std::rotl(h + d[i] * P5, 11) * P1;
    }
    h ^= h >> 15;
    h *= P2;
    h ^= h >> 13;
    h *= P3;
    h ^= h >> 16;
    return h;
}

std::string Patch(const Bytes& data, const Bytes& index, Bytes& new_data, Bytes& new_index) {
    try {
        Bytes d = data, x = index;
        if (auto error = Compact(d, x); !error.empty()) {
            return error;
        }
        Profile p;
        if (auto error = Open(d, p); !error.empty()) {
            return error;
        }
        // The same length, so only the first block changes.
        constexpr std::string_view Stock =
            "\"ActiveRosterType\":\"None\",\n\"ActiveRosterSaveSlot\":-1";
        constexpr std::string_view Custom =
            "\"ActiveRosterType\":\"Custom\",\"ActiveRosterSaveSlot\":0";
        static_assert(Stock.size() == Custom.size());
        constexpr size_t BlockSize = 65536;
        const auto text = AsText(p.text);
        if (text.find("\"ActiveRosterType\":\"Custom\"") != text.npos) {
            return "already";
        }
        const size_t at = text.find(Stock);
        if (at == text.npos || text.find(Stock, at + 1) != text.npos) {
            return "roster setting not found in profile";
        }
        if (at + Stock.size() >= BlockSize || p.blocks.empty() || p.text.size() < BlockSize) {
            return "unexpected profile layout";
        }
        std::ranges::copy(Custom, p.text.begin() + at);

        const Bytes first(p.text.begin(), p.text.begin() + BlockSize);
        const Bytes packed = Lz4Compress(first);
        Bytes check;
        Lz4Decode(packed, 0, packed.size(), check);
        if (check != first) {
            return "internal compression check failed";
        }

        Bytes payload{1};
        Append(payload, d, 53, 7);
        Append<u32>(payload, static_cast<u32>(packed.size()));
        Append(payload, packed, 0, packed.size());
        for (size_t i = 1; i < p.blocks.size(); i++) {
            Append(payload, d, p.blocks[i].at, 4 + p.blocks[i].size);
        }
        Append<u32>(payload, 0);
        Append<u32>(payload, Xxh32(p.text));
        Append<u32>(payload, static_cast<u32>(p.text.size()));

        const size_t old_end = p.trailer_at + 4;
        const s64 new_size = static_cast<s64>(16 + payload.size());
        const s64 delta = new_size - static_cast<s64>(old_end - 36);
        Bytes out;
        Append(out, d, 0, 36);
        Append<u64>(out, payload.size());
        Append(out, d, 44, 8);
        Append(out, payload, 0, payload.size());
        Append(out, d, old_end, d.size() - old_end);

        bool found = false;
        for (size_t at_entry = 0; at_entry + 80 <= x.size(); at_entry += 80) {
            std::string_view name = AsText(x).substr(at_entry, 32);
            name = name.substr(0, name.find_last_not_of('\0') + 1);
            const s64 start = Read<s64>(x, at_entry + 48);
            const s64 end = Read<s64>(x, at_entry + 56);
            if (name == "Profile0") {
                if (start != 36 || end != static_cast<s64>(old_end)) {
                    return "unexpected profile index";
                }
                Write<s64>(x, at_entry + 40, new_size);
                Write<s64>(x, at_entry + 56, 36 + new_size);
                found = true;
            } else if (start >= static_cast<s64>(old_end)) {
                Write<s64>(x, at_entry + 48, start + delta);
                Write<s64>(x, at_entry + 56, end + delta);
            }
        }
        if (!found) {
            return "profile entry missing in index";
        }
        new_data = std::move(out);
        new_index = std::move(x);
        return "";
    } catch (const std::exception& e) {
        return std::string{"could not read profile: "} + e.what();
    }
}

bool IsWhole(const Bytes& data, const Bytes& index) {
    try {
        Bytes d = data, x = index;
        return !x.empty() && Compact(d, x).empty();
    } catch (const std::exception&) {
        return false;
    }
}

bool UsesCustomSlot0(const Bytes& data, const Bytes& index) {
    try {
        Bytes d = data, x = index;
        Profile p;
        if (!Compact(d, x).empty() || !Open(d, p).empty()) {
            return false;
        }
        const auto text = AsText(p.text);
        constexpr std::string_view Type = "\"ActiveRosterType\":\"Custom\",";
        constexpr std::string_view Slot = "\"ActiveRosterSaveSlot\":0";
        size_t at = text.find(Type);
        if (at == text.npos) {
            return false;
        }
        at += Type.size();
        if (at < text.size() && text[at] == '\n') {
            at++;
        }
        return text.substr(at, Slot.size()) == Slot;
    } catch (const std::exception&) {
        return false;
    }
}

std::optional<bool> IsFirstBoot(const Bytes& data, const Bytes& index) {
    try {
        Bytes d = data, x = index;
        Profile p;
        if (!Compact(d, x).empty() || !Open(d, p).empty()) {
            return std::nullopt;
        }
        const auto text = AsText(p.text);
        return text.find("\"Value\":1,\n\"StringId\":\"IsFirstBootflowMode\"") != text.npos ||
               text.find("\"Value\":1,\n\"StringId\":\"IsFirstBoot\"") != text.npos;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

} // namespace RosterProfile
