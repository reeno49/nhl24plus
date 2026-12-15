// SPDX-FileCopyrightText: Copyright 2026 NHL24Plus contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// nhlport stage 16a: texture upload profiler (NHLPORT_UPLOAD_PROF=1, off by default).
// Measurement only, no behaviour change. Answers: what does each guest -> image upload carry, why
// did it happen, how long did it take on the CPU, and does it look avoidable?
//
// nhl24_uploads.csv: one row per upload, only for GPU frames that upload >= 20 MB in total.
//   role        what the image was being used for when the upload happened
//   new         1 = first upload of this image object
//   seen        uploads of the same address/size/format before this one (any image object)
//   same        1 = sampled guest bytes equal the previous upload of that key, 0 = changed,
//               -1 = unknown (first time, or the data lives in a GPU buffer)
//   zero        1 = all sampled guest bytes are zero, -1 = unknown
//   cleared     1 = the pass binding this target clears it right after the upload
//   small_draw  1 = first draw into the target has <= 6 indices and no blending (maybe full-screen)
//   *_us        CPU time: staging allocation, guest copy, detile recording, upload recording
//   frame_*     totals of the whole GPU frame; create_us = time spent creating images
// Data is compared on up to 64 spread-out samples of 256 bytes, so "same" is a strong hint and not
// a proof. nhl24_diag.log gets an "upload-prof" total and the biggest repeat uploads every 10 s.

#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>
#include <fmt/format.h>
#include "common/diag_log.h"
#include "common/types.h"

namespace VideoCore {

/// nhlport stage 16b (NHLPORT_SKIP_TARGET_FILL): what to do with the first upload of a brand new
/// colour or depth target. 0 = upload as usual (default), 1 = clear it instead when the old
/// contents are in game memory, 2 = also when they are in a GPU-written buffer.
inline u32 SkipTargetFillMode() {
    static const u32 mode = [] {
        const char* v = std::getenv("NHLPORT_SKIP_TARGET_FILL");
        return v && v[0] == '1' ? 1u : v && v[0] == '2' ? 2u : 0u;
    }();
    return mode;
}

} // namespace VideoCore

namespace VideoCore::UploadProf {

inline const bool on = [] {
    const char* v = std::getenv("NHLPORT_UPLOAD_PROF");
    return v && v[0] == '1';
}();

enum class Role : u32 { Other, Texture, Storage, Colour, Depth, Expand, DepthRecreate, Present, Num };
inline constexpr std::array<const char*, static_cast<size_t>(Role::Num)> RoleNames{
    "other", "texture", "storage", "colour", "depth", "expand", "depth-recreate", "present"};

struct Hint {
    Role role = Role::Other;
    bool cleared = false;
    bool small_draw = false;
};

// Set by the callers around the code that may upload.
inline thread_local Hint hint{};
// Filled by BufferCache::ObtainBufferForImage and TimedInsert.
inline thread_local u64 alloc_ns{};
inline thread_local u64 copy_ns{};
inline thread_local u64 create_ns{};

inline u64 NowNs() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count());
}

/// Names the current use. An outer, more specific scope wins unless `force` is set.
class Scope {
public:
    explicit Scope(Role role, bool cleared = false, bool small_draw = false, bool force = false) {
        if (on) {
            saved = hint;
            if (force || hint.role == Role::Other) {
                hint = {role, cleared, small_draw};
            }
        }
    }
    ~Scope() {
        if (on) {
            hint = saved;
        }
    }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

private:
    Hint saved{};
};

struct Upload {
    Hint hint{};
    bool first{};
    bool cpu_dirty{};
    bool gpu_dirty{};
    bool gpu_buffer{}; ///< source is a GPU-written buffer, guest bytes are not current
    bool tiled{};
    u32 width{};
    u32 height{};
    u32 layers{};
    u32 mips{};
    u32 format{};
    std::string format_name;
    u64 address{};
    u64 bytes{};
    u64 sample_hash{};
    bool sample_zero{};
    u64 alloc_ns{};
    u64 copy_ns{};
    u64 detile_ns{};
    u64 upload_ns{};
    // Filled in by Record
    u64 seen{};
    int same{-1};
};

struct KeyStat {
    u64 uploads{};
    u64 last_hash{};
    bool has_hash{};
    u64 win_uploads{}; ///< since the last 10 s report
    u64 win_bytes{};
    u64 win_same{};
    std::string desc;
};

struct Totals {
    u64 n{}, bytes{};
    void Add(u64 b) {
        ++n;
        bytes += b;
    }
};

struct State {
    std::mutex mutex;
    std::ofstream csv;
    std::filesystem::path dir;
    std::vector<Upload> frame;
    u64 frame_no{~u64{0}};
    u64 frame_bytes{};
    u64 frame_create_ns{};
    std::unordered_map<u64, KeyStat> keys;
    // 10 s window
    u64 last_report_ns{};
    std::array<Totals, static_cast<size_t>(Role::Num)> by_role{};
    Totals all, fresh_target, cleared, same, zero, gpu_buffer;
    u64 cpu_ns{}, create_ns{}, big_frames{};
    // stage 16b: uploads that did not happen, [depth][from gpu buffer]
    std::array<std::array<Totals, 2>, 2> skipped{};
};

inline State& S() {
    static State state;
    return state;
}

inline constexpr u64 BigFrameBytes = 20ull << 20;

inline void CloseFrame(State& s) {
    if (s.frame_bytes >= BigFrameBytes) {
        ++s.big_frames;
        if (!s.csv.is_open()) {
            s.csv.open(s.dir / "nhl24_uploads.csv", std::ios::trunc);
            s.csv << "gpu_frame,frame_kb,frame_uploads,frame_create_us,role,new,seen,same,zero,cause,"
                     "source,cleared,small_draw,width,height,layers,mips,format,tiled,kb,address,"
                     "alloc_us,copy_us,detile_us,upload_us\n";
        }
        std::string out;
        for (const Upload& u : s.frame) {
            fmt::format_to(std::back_inserter(out),
                           "{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{:#x},{},{},{},{}\n",
                           s.frame_no, s.frame_bytes >> 10, s.frame.size(), s.frame_create_ns / 1000,
                           RoleNames[static_cast<size_t>(u.hint.role)], u.first ? 1 : 0, u.seen,
                           u.same, u.gpu_buffer ? -1 : (u.sample_zero ? 1 : 0),
                           u.first       ? "new"
                           : u.gpu_dirty ? "gpu"
                           : u.cpu_dirty ? "cpu"
                                         : "maybe",
                           u.gpu_buffer ? "gpu-buffer" : "guest", u.hint.cleared ? 1 : 0,
                           u.hint.small_draw ? 1 : 0, u.width, u.height, u.layers, u.mips,
                           u.format_name, u.tiled ? 1 : 0, u.bytes >> 10, u.address,
                           u.alloc_ns / 1000, u.copy_ns / 1000, u.detile_ns / 1000,
                           u.upload_ns / 1000);
        }
        s.csv << out;
        s.csv.flush();
    }
    s.frame.clear();
    s.frame_bytes = 0;
    s.frame_create_ns = 0;
}

inline void Report(State& s, u64 now) {
    if (s.last_report_ns == 0) {
        s.last_report_ns = now;
        return;
    }
    if (now - s.last_report_ns < 10'000'000'000ull) {
        return;
    }
    const auto mb = [](u64 b) { return b >> 20; };
    std::string roles;
    for (size_t i = 0; i < s.by_role.size(); ++i) {
        if (s.by_role[i].n) {
            fmt::format_to(std::back_inserter(roles), " {} {}x {} MB", RoleNames[i], s.by_role[i].n,
                           mb(s.by_role[i].bytes));
        }
    }
    Diag::Event("upload-prof",
                fmt::format("{:.0f} s: {} uploads {} MB, cpu {} ms, image creation {} ms, frames >= 20 "
                            "MB {} |{} | maybe avoidable (overlapping): new targets {}x {} MB, "
                            "cleared right after {}x {} MB, same data {}x {} MB, all zero {}x {} MB "
                            "| from gpu buffers {}x {} MB",
                            (now - s.last_report_ns) / 1e9, s.all.n, mb(s.all.bytes),
                            s.cpu_ns / 1'000'000, s.create_ns / 1'000'000, s.big_frames, roles,
                            s.fresh_target.n, mb(s.fresh_target.bytes), s.cleared.n,
                            mb(s.cleared.bytes), s.same.n, mb(s.same.bytes), s.zero.n,
                            mb(s.zero.bytes), s.gpu_buffer.n, mb(s.gpu_buffer.bytes)));
    if (SkipTargetFillMode() != 0) {
        const auto& k = s.skipped;
        Diag::Event("upload-skip",
                    fmt::format("first fills skipped: colour {}x {} MB from game memory, {}x {} MB "
                                "from gpu buffers | depth {}x {} MB from game memory, {}x {} MB "
                                "from gpu buffers",
                                k[0][0].n, mb(k[0][0].bytes), k[0][1].n, mb(k[0][1].bytes),
                                k[1][0].n, mb(k[1][0].bytes), k[1][1].n, mb(k[1][1].bytes)));
    }
    std::vector<const KeyStat*> top;
    for (const auto& [key, stat] : s.keys) {
        if (stat.win_uploads > 1) {
            top.push_back(&stat);
        }
    }
    const size_t count = std::min<size_t>(top.size(), 6);
    std::partial_sort(top.begin(), top.begin() + count, top.end(),
                      [](const KeyStat* a, const KeyStat* b) { return a->win_bytes > b->win_bytes; });
    for (size_t i = 0; i < count; ++i) {
        Diag::Event("upload-top",
                    fmt::format("{}: {}x {} MB, same data {}x", top[i]->desc, top[i]->win_uploads,
                                mb(top[i]->win_bytes), top[i]->win_same));
    }
    if (s.keys.size() > 50'000) {
        s.keys.clear();
    }
    for (auto& [key, stat] : s.keys) {
        stat.win_uploads = stat.win_bytes = stat.win_same = 0;
    }
    s.by_role = {};
    s.all = s.fresh_target = s.cleared = s.same = s.zero = s.gpu_buffer = {};
    s.cpu_ns = s.create_ns = s.big_frames = 0;
    s.skipped = {};
    s.last_report_ns = now;
}

inline void NextFrame(State& s, u64 gpu_frame) {
    if (s.frame_no != gpu_frame) {
        CloseFrame(s);
        s.frame_no = gpu_frame;
        Report(s, NowNs());
    }
}

/// Stage 16b: a first upload that was replaced by a clear.
inline void RecordSkip(u64 gpu_frame, bool depth, bool gpu_buffer, u64 bytes) {
    State& s = S();
    std::scoped_lock lk{s.mutex};
    NextFrame(s, gpu_frame);
    s.skipped[depth ? 1 : 0][gpu_buffer ? 1 : 0].Add(bytes);
}

inline void Record(u64 gpu_frame, Upload u) {
    State& s = S();
    std::scoped_lock lk{s.mutex};
    NextFrame(s, gpu_frame);

    const u64 key = u.address ^ (u.bytes * 0x9E3779B97F4A7C15ull) ^ (u64{u.format} << 48) ^
                    (u64{u.width} << 20);
    KeyStat& k = s.keys[key];
    u.seen = k.uploads;
    if (!u.gpu_buffer) {
        if (k.has_hash) {
            u.same = k.last_hash == u.sample_hash ? 1 : 0;
        }
        k.last_hash = u.sample_hash;
        k.has_hash = true;
    } else {
        k.has_hash = false;
    }
    if (k.uploads == 0) {
        k.desc = fmt::format("{} {}x{} layers {} mips {} {} @ {:#x}",
                             RoleNames[static_cast<size_t>(u.hint.role)], u.width, u.height, u.layers,
                             u.mips, u.format_name, u.address);
    }
    ++k.uploads;
    ++k.win_uploads;
    k.win_bytes += u.bytes;
    k.win_same += u.same == 1 ? 1 : 0;

    s.all.Add(u.bytes);
    s.by_role[static_cast<size_t>(u.hint.role)].Add(u.bytes);
    if (u.first && (u.hint.role == Role::Colour || u.hint.role == Role::Depth)) {
        s.fresh_target.Add(u.bytes);
    }
    if (u.hint.cleared) {
        s.cleared.Add(u.bytes);
    }
    if (u.same == 1) {
        s.same.Add(u.bytes);
    }
    if (u.gpu_buffer) {
        s.gpu_buffer.Add(u.bytes);
    } else if (u.sample_zero) {
        s.zero.Add(u.bytes);
    }
    s.cpu_ns += u.alloc_ns + u.copy_ns + u.detile_ns + u.upload_ns;
    s.create_ns += create_ns;
    s.frame_create_ns += std::exchange(create_ns, 0);
    s.frame_bytes += u.bytes;
    s.frame.push_back(std::move(u));
}

/// Where nhl24_uploads.csv goes. Call once at start-up.
inline void SetDirectory(std::filesystem::path dir) {
    State& s = S();
    std::scoped_lock lk{s.mutex};
    s.dir = std::move(dir);
}

} // namespace VideoCore::UploadProf
