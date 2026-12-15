// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// nhlport stage 15 "pass inspector" (NHLPORT_PASS_INSPECT=1, default off). Helpers used only by
// vk_rasterizer.cpp: the live toggle file rules, pass label guesses, the per-frame pass records
// for the "who reads what" graph, and the frame dump (pass images -> PNG on a worker thread).

#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <filesystem>
#include <iterator>
#include <limits>
#include <map>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <fmt/format.h>
#include <stb_image_write.h>

#include "common/io_file.h"
#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

#include <vulkan/vulkan_format_traits.hpp>

namespace Vulkan::PassInspect {

// ---------------------------------------------------------------------------------------------
// Toggle file rules: "skip <depth|colour|any> <WxH> [vs=0x..] [ps=0x..]"
// W and H are a number, a range "600-700" or "*".

struct Rule {
    enum class Kind : u8 { Any, Depth, Colour };
    Kind kind = Kind::Any;
    u32 wmin = 0, wmax = std::numeric_limits<u32>::max();
    u32 hmin = 0, hmax = std::numeric_limits<u32>::max();
    bool has_size = false;
    u64 vs = 0, ps = 0;
    std::string text;
    u64 hits_total = 0;
    u64 hits_window = 0; ///< since the last status line

    bool MatchSize(u32 w, u32 h) const {
        return w >= wmin && w <= wmax && h >= hmin && h <= hmax;
    }
};

inline std::string Lower(std::string_view s) {
    std::string out(s);
    for (auto& c : out) {
        if (c >= 'A' && c <= 'Z') {
            c = char(c - 'A' + 'a');
        }
    }
    return out;
}

inline bool ParseU32(std::string_view s, u32& v) {
    if (s.empty() || s.size() > 6) {
        return false;
    }
    u32 r = 0;
    for (const char c : s) {
        if (c < '0' || c > '9') {
            return false;
        }
        r = r * 10 + u32(c - '0');
    }
    v = r;
    return true;
}

inline bool ParseRange(std::string_view s, u32& lo, u32& hi) {
    if (s == "*") {
        lo = 0;
        hi = std::numeric_limits<u32>::max();
        return true;
    }
    const auto dash = s.find('-');
    if (dash == std::string_view::npos) {
        if (!ParseU32(s, lo)) {
            return false;
        }
        hi = lo;
        return true;
    }
    if (!ParseU32(s.substr(0, dash), lo) || !ParseU32(s.substr(dash + 1), hi)) {
        return false;
    }
    if (hi < lo) {
        std::swap(lo, hi);
    }
    return true;
}

inline bool ParseHex(std::string_view s, u64& v) {
    if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s.remove_prefix(2);
    }
    if (s.empty() || s.size() > 16) {
        return false;
    }
    u64 r = 0;
    for (const char c : s) {
        u32 d;
        if (c >= '0' && c <= '9') {
            d = u32(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            d = u32(c - 'a' + 10);
        } else if (c >= 'A' && c <= 'F') {
            d = u32(c - 'A' + 10);
        } else {
            return false;
        }
        r = (r << 4) | d;
    }
    v = r;
    return true;
}

/// One line -> rule. Returns false with err set when the line is not a valid rule.
inline bool ParseRule(std::string_view line, Rule& r, std::string& err) {
    std::vector<std::string_view> tok;
    size_t i = 0;
    while (i < line.size()) {
        while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) {
            ++i;
        }
        size_t j = i;
        while (j < line.size() && line[j] != ' ' && line[j] != '\t') {
            ++j;
        }
        if (j > i) {
            tok.push_back(line.substr(i, j - i));
        }
        i = j;
    }
    if (tok.empty() || Lower(tok[0]) != "skip") {
        err = "a rule starts with 'skip'";
        return false;
    }
    bool kind_set = false;
    for (size_t t = 1; t < tok.size(); ++t) {
        const std::string w = Lower(tok[t]);
        if (w == "depth") {
            r.kind = Rule::Kind::Depth;
            kind_set = true;
        } else if (w == "colour" || w == "color") {
            r.kind = Rule::Kind::Colour;
            kind_set = true;
        } else if (w == "any") {
            r.kind = Rule::Kind::Any;
            kind_set = true;
        } else if (w.rfind("vs=", 0) == 0) {
            if (!ParseHex(std::string_view(w).substr(3), r.vs)) {
                err = fmt::format("bad shader address '{}'", tok[t]);
                return false;
            }
        } else if (w.rfind("ps=", 0) == 0) {
            if (!ParseHex(std::string_view(w).substr(3), r.ps)) {
                err = fmt::format("bad shader address '{}'", tok[t]);
                return false;
            }
        } else if (w == "*") {
            r.has_size = false;
        } else if (const auto x = w.find('x'); x != std::string::npos) {
            const std::string_view sv(w);
            if (!ParseRange(sv.substr(0, x), r.wmin, r.wmax) ||
                !ParseRange(sv.substr(x + 1), r.hmin, r.hmax)) {
                err = fmt::format("bad size '{}' (use WxH, 600-700x*, ...)", tok[t]);
                return false;
            }
            r.has_size = true;
        } else {
            err = fmt::format("unknown word '{}'", tok[t]);
            return false;
        }
    }
    if (!kind_set) {
        err = "say which draws: depth, colour or any";
        return false;
    }
    if (!r.has_size && !r.vs && !r.ps) {
        err = "needs a size or vs=/ps= (would skip everything)";
        return false;
    }
    r.text = std::string(line.substr(line.find_first_not_of(" \t")));
    while (!r.text.empty() && (r.text.back() == ' ' || r.text.back() == '\t' ||
                               r.text.back() == '\r')) {
        r.text.pop_back();
    }
    return true;
}

inline constexpr std::string_view kToggleTemplate =
    "# NHL 24 pass toggles (nhlport stage 15 pass inspector).\n"
    "# Read about once a second while the game runs (needs NHLPORT_PASS_INSPECT=1).\n"
    "# Save this file and the change applies within about a second, no restart.\n"
    "#\n"
    "# One rule per line; a line starting with # is off. Remove the # to turn a rule on:\n"
    "#   skip depth 1792x1024           depth-only draws into a 1792x1024 depth target\n"
    "#   skip colour 600-700x*          colour draws whose first target is 600-700 wide\n"
    "#   skip colour 1000-1100x580-620  width and height ranges\n"
    "#   skip any * vs=0x11036ed000     every draw with this vertex shader\n"
    "# Sizes match the register size or the image size (dyn-res changes the image size,\n"
    "# so use ranges). Draws that clear a target are always kept. Up to 16 rules.\n"
    "#\n"
    "# Frame dump: press F1 in game, or create a file named dump_frame.txt next to this one.\n";

// ---------------------------------------------------------------------------------------------
// Pass labels (guesses from size and targets; NHL 24 outputs 1920x1080, main view is dyn-res).

inline std::string GuessLabel(char kind, u32 w, u32 h, u32 ncolor, bool depth) {
    if (kind == 'C') {
        return "compute";
    }
    const double rw = double(w) / 1920.0;
    const double aspect = h ? double(w) / double(h) : 0.0;
    const bool wide169 = aspect > 1.65 && aspect < 1.85;
    if (kind == 'D') {
        if (w >= 1024 && std::abs(aspect - 1.0) < 0.15) {
            return "shadow map? (square depth)";
        }
        if (w >= 1024 && aspect > 1.9) {
            return "shadow atlas? (wide depth)";
        }
        if (wide169 && rw >= 0.75) {
            return "depth prepass (main view)";
        }
        return w >= 1024 ? "depth-only (large)" : "depth-only (small)";
    }
    if (w == 1920 && h == 1080) {
        return depth ? "full-res 3D (1920x1080)" : "full-res post/UI (1920x1080)";
    }
    if (wide169) {
        if (rw >= 0.75 && rw < 0.97) {
            if (ncolor >= 3) {
                return "G-buffer? (main view)";
            }
            return depth ? "main view colour" : "main-size post";
        }
        if (rw >= 0.6) {
            return "~2/3-res colour";
        }
        if (rw >= 0.45) {
            return "~half-res (bloom/AO?)";
        }
        if (rw >= 0.28) {
            return "~third-res (blur/bloom?)";
        }
        if (rw >= 0.2) {
            return "~quarter-res (blur?)";
        }
        return "tiny (luminance/blur?)";
    }
    if (aspect > 1.9 && aspect < 2.1 && w <= 1024) {
        return "2:1 small (env/reflection?)";
    }
    if (std::abs(aspect - 1.0) < 0.05) {
        return w <= 64 ? "tiny square (luminance?)" : "square colour (cube/env/lut?)";
    }
    return "other colour";
}

/// A toggle-file line that would match this pass (sizes +-6% so dyn-res steps stay inside).
inline std::string SuggestRule(char kind, u32 w, u32 h) {
    if (kind == 'C' || !w || !h) {
        return {};
    }
    const auto lo = [](u32 v) { return u32(std::floor(v * 0.94)); };
    const auto hi = [](u32 v) { return u32(std::ceil(v * 1.06)); };
    return fmt::format("skip {} {}-{}x{}-{}", kind == 'D' ? "depth" : "colour", lo(w), hi(w),
                       lo(h), hi(h));
}

// ---------------------------------------------------------------------------------------------
// Per-frame pass records ("who reads what").

struct Target {
    u64 addr;
    u32 size;
    u32 w, h;
    vk::Format fmt;
    bool is_depth;
    u32 image_index;
    u8 slot; ///< 0-7 colour attachment, 8 depth, 9 storage write
};

/// reads / read_by entries: pass index, kOtherFrame set = previous frame (reads) or next frame
/// (read_by).
inline constexpr u32 kOtherFrame = 1u << 31;

struct PassRec {
    u32 index = 0;
    char kind = 'R'; ///< 'R' colour render, 'D' depth-only render, 'C' compute (dispatch run)
    u32 w = 0, h = 0;
    u32 reg_w = 0, reg_h = 0;
    u32 ncolor = 0;
    bool depth = false;
    u32 draws = 0;   ///< draws / dispatches tracked into this pass
    u32 skipped = 0; ///< draws dropped by a skip switch while this pass was current
    u64 vs = 0, ps = 0;
    std::vector<Target> targets;
    std::vector<u32> reads;   ///< passes this one samples images of ("p3", "p12@prev")
    u32 static_reads = 0;     ///< texture binds of images no pass wrote this or last frame
    std::vector<u32> read_by; ///< passes that sample this one's images ("p15", "p2@next")
    std::string label;
};

struct Writer {
    u64 frame;
    u32 pass;
    u32 size;
};

template <typename T>
inline void AddUnique(std::vector<T>& v, T x, size_t cap = 48) {
    if (v.size() < cap && std::find(v.begin(), v.end(), x) == v.end()) {
        v.push_back(std::move(x));
    }
}

inline std::string PassList(const std::vector<u32>& v, const char* other) {
    std::string out;
    for (const u32 x : v) {
        fmt::format_to(std::back_inserter(out), "{}p{}{}", out.empty() ? "" : " ",
                       x & ~kOtherFrame, (x & kOtherFrame) ? other : "");
    }
    return out;
}

inline std::string Slug(std::string_view s) {
    std::string out;
    for (const char c : s) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
        if (ok) {
            out += c;
        } else if (!out.empty() && out.back() != '-') {
            out += '-';
        }
    }
    while (!out.empty() && out.back() == '-') {
        out.pop_back();
    }
    return out;
}

/// Catalogue entry: one per (label, kind, colour count, depth, first target format).
struct CatEntry {
    std::string label;
    char kind = 'R';
    u32 ncolor = 0;
    bool depth = false;
    std::string fmt;
    std::vector<std::string> sizes;
    std::vector<std::string> readers;
    u64 frames = 0;
    u64 last_frame = ~u64{0};
    u64 passes = 0;
    u64 draws = 0;
    u32 draws_max = 0;
    u64 unread = 0;
    std::string rule;
};

struct State {
    // switches
    u32 graph_secs = 10;
    // frame / pass tracking (GPU thread)
    u64 frame = ~u64{0};
    u64 sig = 0;
    bool open = false;
    bool cur_sampled = false;
    std::vector<PassRec> cur;
    std::vector<PassRec> prev;
    u64 prev_frame = ~u64{0};
    bool prev_sampled = false;
    std::map<u64, Writer> writers;
    u32 pending_skipped = 0;
    std::chrono::steady_clock::time_point next_sample{};
    // toggle file
    std::filesystem::path toggles_path;
    std::filesystem::path trigger_path;
    std::filesystem::file_time_type toggles_mtime{};
    bool toggles_seen = false;
    std::chrono::steady_clock::time_point next_check{};
    std::chrono::steady_clock::time_point next_status{};
    std::vector<Rule> rules;
    u64 status_frame = 0;
    // outputs
    std::filesystem::path log_dir;
    std::FILE* graph = nullptr;
    std::map<std::string, CatEntry> cat;
    u64 samples = 0;
    // frame dump
    u64 dump_frame = ~u64{0};
    std::filesystem::path dump_dir;
    u32 dump_images = 0;
    u32 dump_skipped = 0;
};

// ---------------------------------------------------------------------------------------------
// Frame dump: format conversion to 8-bit RGBA + PNG writing on a worker thread.

inline float HalfToFloat(u16 h) {
    const u32 sign = u32(h >> 15) << 31;
    u32 exp = (h >> 10) & 0x1f;
    u32 mant = h & 0x3ff;
    u32 bits;
    if (exp == 0) {
        if (mant == 0) {
            bits = sign;
        } else {
            exp = 127 - 15 + 1;
            while ((mant & 0x400) == 0) {
                mant <<= 1;
                --exp;
            }
            mant &= 0x3ff;
            bits = sign | (exp << 23) | (mant << 13);
        }
    } else if (exp == 31) {
        bits = sign | 0x7f800000u | (mant << 13);
    } else {
        bits = sign | ((exp + 127 - 15) << 23) | (mant << 13);
    }
    float f;
    std::memcpy(&f, &bits, 4);
    return f;
}

/// Unsigned small float (R11G11B10): mant_bits 6 (11-bit) or 5 (10-bit), exponent 5 bits.
inline float UFloat(u32 v, u32 mant_bits) {
    const u32 mant = v & ((1u << mant_bits) - 1);
    const u32 exp = (v >> mant_bits) & 0x1f;
    if (exp == 0) {
        return std::ldexp(float(mant) / float(1u << mant_bits), -14);
    }
    if (exp == 31) {
        return mant ? 0.0f : 65504.0f;
    }
    return std::ldexp(1.0f + float(mant) / float(1u << mant_bits), int(exp) - 15);
}

struct DumpJob {
    std::filesystem::path path; ///< without extension
    std::vector<u8> data;
    vk::Format fmt;
    bool is_depth;
    u32 w, h;
    u32 texel; ///< bytes per texel in data
};

/// Decodes up to 4 channels per texel into floats; false when the format is not handled.
inline bool DecodeTexel(vk::Format f, const u8* p, float c[4], u32& nch) {
    const auto un8 = [&](u32 i) { return float(p[i]) / 255.0f; };
    const auto sn8 = [&](u32 i) { return std::max(float(s8(p[i])) / 127.0f, -1.0f) * 0.5f + 0.5f; };
    const auto u16v = [&](u32 i) {
        u16 v;
        std::memcpy(&v, p + 2 * i, 2);
        return v;
    };
    const auto f32v = [&](u32 i) {
        float v;
        std::memcpy(&v, p + 4 * i, 4);
        return v;
    };
    u32 v32;
    std::memcpy(&v32, p, 4);
    c[0] = c[1] = c[2] = 0.0f;
    c[3] = 1.0f;
    switch (f) {
    case vk::Format::eR8G8B8A8Unorm:
    case vk::Format::eR8G8B8A8Srgb:
    case vk::Format::eR8G8B8A8Uint:
        c[0] = un8(0), c[1] = un8(1), c[2] = un8(2), c[3] = un8(3), nch = 4;
        return true;
    case vk::Format::eB8G8R8A8Unorm:
    case vk::Format::eB8G8R8A8Srgb:
        c[0] = un8(2), c[1] = un8(1), c[2] = un8(0), c[3] = un8(3), nch = 4;
        return true;
    case vk::Format::eR8G8B8A8Snorm:
        c[0] = sn8(0), c[1] = sn8(1), c[2] = sn8(2), c[3] = sn8(3), nch = 4;
        return true;
    case vk::Format::eR8Unorm:
    case vk::Format::eR8Uint:
        c[0] = un8(0), nch = 1;
        return true;
    case vk::Format::eR8G8Unorm:
    case vk::Format::eR8G8Uint:
        c[0] = un8(0), c[1] = un8(1), nch = 2;
        return true;
    case vk::Format::eR8G8Snorm:
        c[0] = sn8(0), c[1] = sn8(1), nch = 2;
        return true;
    case vk::Format::eA2B10G10R10UnormPack32:
    case vk::Format::eA2B10G10R10UintPack32:
        c[0] = float(v32 & 0x3ff) / 1023.0f, c[1] = float((v32 >> 10) & 0x3ff) / 1023.0f,
        c[2] = float((v32 >> 20) & 0x3ff) / 1023.0f, c[3] = float(v32 >> 30) / 3.0f, nch = 4;
        return true;
    case vk::Format::eA2R10G10B10UnormPack32:
        c[2] = float(v32 & 0x3ff) / 1023.0f, c[1] = float((v32 >> 10) & 0x3ff) / 1023.0f,
        c[0] = float((v32 >> 20) & 0x3ff) / 1023.0f, c[3] = float(v32 >> 30) / 3.0f, nch = 4;
        return true;
    case vk::Format::eB10G11R11UfloatPack32:
        c[0] = UFloat(v32 & 0x7ff, 6), c[1] = UFloat((v32 >> 11) & 0x7ff, 6),
        c[2] = UFloat(v32 >> 22, 5), nch = 3;
        return true;
    case vk::Format::eR16G16B16A16Sfloat:
        for (u32 i = 0; i < 4; ++i) {
            c[i] = HalfToFloat(u16v(i));
        }
        nch = 4;
        return true;
    case vk::Format::eR16G16Sfloat:
        c[0] = HalfToFloat(u16v(0)), c[1] = HalfToFloat(u16v(1)), nch = 2;
        return true;
    case vk::Format::eR16Sfloat:
        c[0] = HalfToFloat(u16v(0)), nch = 1;
        return true;
    case vk::Format::eR16G16B16A16Unorm:
    case vk::Format::eR16G16B16A16Uint:
        for (u32 i = 0; i < 4; ++i) {
            c[i] = float(u16v(i)) / 65535.0f;
        }
        nch = 4;
        return true;
    case vk::Format::eR16G16Unorm:
    case vk::Format::eR16G16Uint:
        c[0] = float(u16v(0)) / 65535.0f, c[1] = float(u16v(1)) / 65535.0f, nch = 2;
        return true;
    case vk::Format::eR16Unorm:
    case vk::Format::eR16Uint:
        c[0] = float(u16v(0)) / 65535.0f, nch = 1;
        return true;
    case vk::Format::eR16G16B16A16Snorm:
        for (u32 i = 0; i < 4; ++i) {
            c[i] = std::max(float(s16(u16v(i))) / 32767.0f, -1.0f) * 0.5f + 0.5f;
        }
        nch = 4;
        return true;
    case vk::Format::eR16G16Snorm:
        c[0] = std::max(float(s16(u16v(0))) / 32767.0f, -1.0f) * 0.5f + 0.5f;
        c[1] = std::max(float(s16(u16v(1))) / 32767.0f, -1.0f) * 0.5f + 0.5f;
        nch = 2;
        return true;
    case vk::Format::eR32Sfloat:
        c[0] = f32v(0), nch = 1;
        return true;
    case vk::Format::eR32Uint:
        c[0] = float(v32), nch = 1;
        return true;
    case vk::Format::eR32G32Sfloat:
        c[0] = f32v(0), c[1] = f32v(1), nch = 2;
        return true;
    case vk::Format::eR32G32B32A32Sfloat:
        for (u32 i = 0; i < 4; ++i) {
            c[i] = f32v(i);
        }
        nch = 4;
        return true;
    default:
        return false;
    }
}

inline bool IsFloatFormat(vk::Format f) {
    switch (f) {
    case vk::Format::eB10G11R11UfloatPack32:
    case vk::Format::eR16G16B16A16Sfloat:
    case vk::Format::eR16G16Sfloat:
    case vk::Format::eR16Sfloat:
    case vk::Format::eR32Sfloat:
    case vk::Format::eR32G32Sfloat:
    case vk::Format::eR32G32B32A32Sfloat:
        return true;
    default:
        return false;
    }
}

/// Converts a readback to RGBA8 (alpha forced opaque). Depth and one-channel non-8-bit images
/// become grey, stretched between the smallest and largest value that is not 0 or 1 (clear
/// values), so near/far structure is visible. HDR float colour gets x/(1+x) + gamma 2.2.
inline bool ToRgba8(const DumpJob& job, std::vector<u8>& out, std::string& note) {
    const u64 n = u64(job.w) * job.h;
    if (job.data.size() < n * job.texel) {
        note = "short readback";
        return false;
    }
    out.assign(n * 4, 255);
    const u8* src = job.data.data();
    if (job.is_depth) {
        std::vector<float> v(n);
        for (u64 i = 0; i < n; ++i) {
            const u8* p = src + i * job.texel;
            if (job.texel == 2) {
                u16 d;
                std::memcpy(&d, p, 2);
                v[i] = float(d) / 65535.0f;
            } else if (job.fmt == vk::Format::eD24UnormS8Uint ||
                       job.fmt == vk::Format::eX8D24UnormPack32) {
                u32 d;
                std::memcpy(&d, p, 4);
                v[i] = float(d & 0xffffff) / 16777215.0f;
            } else {
                std::memcpy(&v[i], p, 4);
            }
        }
        float lo = 1.0f, hi = 0.0f;
        for (const float x : v) {
            if (x > 0.0f && x < 1.0f) {
                lo = std::min(lo, x);
                hi = std::max(hi, x);
            }
        }
        if (hi <= lo) {
            lo = 0.0f, hi = 1.0f;
        }
        note = fmt::format("depth stretched {:.6f}..{:.6f}", lo, hi);
        for (u64 i = 0; i < n; ++i) {
            const float t = std::clamp((v[i] - lo) / (hi - lo), 0.0f, 1.0f);
            const u8 g = u8(t * 255.0f + 0.5f);
            out[i * 4 + 0] = out[i * 4 + 1] = out[i * 4 + 2] = g;
        }
        return true;
    }
    float c[4];
    u32 nch = 0;
    if (!DecodeTexel(job.fmt, src, c, nch)) {
        note = fmt::format("format {} not converted", vk::to_string(job.fmt));
        return false;
    }
    const bool is_float = IsFloatFormat(job.fmt);
    const bool stretch1 = nch == 1 && job.texel > 1;
    float lo = std::numeric_limits<float>::max(), hi = -std::numeric_limits<float>::max();
    float maxc = 0.0f;
    for (u64 i = 0; i < n; ++i) {
        DecodeTexel(job.fmt, src + i * job.texel, c, nch);
        for (u32 k = 0; k < std::min<u32>(nch, 3); ++k) {
            if (std::isfinite(c[k])) {
                lo = std::min(lo, c[k]);
                hi = std::max(hi, c[k]);
                maxc = std::max(maxc, c[k]);
            }
        }
    }
    const bool hdr = is_float && !stretch1 && maxc > 1.0f;
    if (stretch1) {
        if (!(hi > lo)) {
            lo = 0.0f, hi = 1.0f;
        }
        note = fmt::format("1 channel stretched {:.6g}..{:.6g}", lo, hi);
    } else if (hdr) {
        note = fmt::format("HDR (max {:.4g}) tone-mapped x/(1+x), gamma 2.2", maxc);
    }
    for (u64 i = 0; i < n; ++i) {
        DecodeTexel(job.fmt, src + i * job.texel, c, nch);
        u8* o = &out[i * 4];
        if (stretch1) {
            const float t = std::isfinite(c[0]) ? std::clamp((c[0] - lo) / (hi - lo), 0.0f, 1.0f)
                                                : 0.0f;
            o[0] = o[1] = o[2] = u8(t * 255.0f + 0.5f);
            continue;
        }
        for (u32 k = 0; k < 3; ++k) {
            float x = std::isfinite(c[k]) ? std::max(c[k], 0.0f) : 0.0f;
            if (hdr) {
                x = std::pow(x / (1.0f + x), 1.0f / 2.2f);
            }
            o[k] = u8(std::clamp(x, 0.0f, 1.0f) * 255.0f + 0.5f);
        }
        if (nch == 1) {
            o[1] = o[2] = o[0];
        }
    }
    return true;
}

/// Background threads write the PNGs so the dump frame stalls mostly for the GPU readbacks.
/// Queued bytes are capped (Push waits) so a dump cannot eat all memory.
class DumpWriter {
public:
    static DumpWriter& Get() {
        static DumpWriter* w = new DumpWriter(); // never destroyed: the thread may still run
        return *w;
    }

    void Push(DumpJob&& job) {
        std::unique_lock lk{mutex};
        cv_room.wait(lk, [&] { return queued_bytes < kMaxQueued || queue.empty(); });
        queued_bytes += job.data.size();
        queue.push_back(std::move(job));
        if (!started) {
            started = true;
            stbi_write_png_compression_level = 2; // speed over size for debug dumps
            for (u32 i = 0; i < kThreads; ++i) {
                std::thread([this] { Run(); }).detach();
            }
        }
        cv_work.notify_one();
    }

private:
    static constexpr u64 kMaxQueued = 512ull << 20;
    static constexpr u32 kThreads = 4;

    void Run() {
        for (;;) {
            DumpJob job;
            {
                std::unique_lock lk{mutex};
                cv_work.wait(lk, [&] { return !queue.empty(); });
                job = std::move(queue.front());
                queue.pop_front();
                queued_bytes -= job.data.size();
            }
            cv_room.notify_all();
            Write(job);
        }
    }

    static void Write(const DumpJob& job) {
        std::vector<u8> rgba;
        std::string note;
        auto path = job.path;
        if (ToRgba8(job, rgba, note)) {
            path += ".png";
            Common::FS::IOFile file(path, Common::FS::FileAccessMode::Create);
            if (file.IsOpen()) {
                auto cb = [](void* ctx, void* data, int size) {
                    static_cast<Common::FS::IOFile*>(ctx)->WriteRaw<u8>(data, size);
                };
                stbi_write_png_to_func(cb, &file, int(job.w), int(job.h), 4, rgba.data(),
                                       int(job.w * 4));
            }
        } else {
            path += ".raw";
            Common::FS::IOFile file(path, Common::FS::FileAccessMode::Create);
            if (file.IsOpen()) {
                file.WriteSpan(std::span<const u8>{job.data.data(), job.data.size()});
            }
        }
        if (!note.empty()) {
            auto txt = job.path;
            txt += ".txt";
            Common::FS::IOFile file(txt, Common::FS::FileAccessMode::Create);
            if (file.IsOpen()) {
                const std::string line = fmt::format("{} {}x{} {}\n", vk::to_string(job.fmt),
                                                     job.w, job.h, note);
                file.WriteSpan(std::span<const char>{line.data(), line.size()});
            }
        }
    }

    std::mutex mutex;
    std::condition_variable cv_work;
    std::condition_variable cv_room;
    std::deque<DumpJob> queue;
    u64 queued_bytes = 0;
    bool started = false;
};

} // namespace Vulkan::PassInspect
