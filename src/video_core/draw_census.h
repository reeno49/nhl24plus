// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// nhlport stage 12a (2026-12-03): draw census, measurement only, NHLPORT_CENSUS=1 (off by
// default). Two questions:
//  1. Which shaders make up the draws/dispatches of heavy frames (lever: make the game draw less).
//  2. How many draws repeat the previous frame exactly (lever: reuse translated work).
// "same state" = a draw/dispatch with the same pipeline, program hashes, user data, flattened
// resource table (buffer/texture sharps), draw size, index buffer, render targets and scissor/
// viewport was seen in the previous GPU frame (set membership, any position).
// "same state+data" = same state AND this draw uploaded nothing new: no stream copy with bytes
// different from the last copy at that address, no arena upload of CPU-written pages, no texture
// upload. Upper bound for replay: buffer contents read through pointers that did not change are
// not checked beyond those uploads, GPU-written data is not checked.
// GPU thread records; the diag sampler thread reports (mutex around the shared totals).

#pragma once

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include <fmt/format.h>
#include "common/types.h"
#include "video_core/perf_counters.h"

namespace VideoCore::Census {

inline const bool on = [] {
    const char* v = std::getenv("NHLPORT_CENSUS");
    return v && v[0] == '1';
}();

// Per-draw data-change signals (GPU thread only, set while a census scope is open).
inline thread_local bool active = false;
inline thread_local u32 d_stream_new = 0; ///< stream copies with bytes new at that address
inline thread_local u32 d_uploads = 0;    ///< arena syncs that uploaded CPU-written pages
inline thread_local u32 d_tex_uploads = 0; ///< texture uploads (RefreshImage)

struct Agg {
    u64 vs = 0, ps = 0; ///< program hashes; compute: vs = CS hash, ps = ~0
    u64 draws = 0, ns = 0, same_state = 0, same_all = 0, frames = 0;
};
struct Totals {
    u64 frames = 0, draws = 0, disp = 0, ns = 0, same_state = 0, same_all = 0;
    u64 runs = 0, run_draws16 = 0, ch_stream = 0, ch_upload = 0, ch_tex = 0;
    void Add(const Totals& o) {
        frames += o.frames, draws += o.draws, disp += o.disp, ns += o.ns;
        same_state += o.same_state, same_all += o.same_all, runs += o.runs;
        run_draws16 += o.run_draws16, ch_stream += o.ch_stream, ch_upload += o.ch_upload;
        ch_tex += o.ch_tex;
    }
};
enum Bucket : u32 { BLight, BMid, BHeavy, BCount };
inline constexpr const char* BucketNames[BCount] = {"<800 draws", "800-1499 draws", "1500+ draws"};

struct Shared {
    std::mutex mu;
    Totals tot[BCount];
    std::unordered_map<u64, Agg> keys[BCount];
};
inline Shared shared;

struct GpuSide {
    u64 frame = ~u64{0};
    Totals cur;
    std::unordered_map<u64, Agg> cur_keys;
    std::unordered_set<u64> prev_sigs, cur_sigs;
    u64 run = 0;
    std::vector<u32> buf; ///< signature scratch
};
inline GpuSide gpu;

inline void CloseRun() {
    if (gpu.run != 0) {
        ++gpu.cur.runs;
        if (gpu.run >= 16) {
            gpu.cur.run_draws16 += gpu.run;
        }
        gpu.run = 0;
    }
}

inline void FinishFrame() {
    CloseRun();
    const u32 b = gpu.cur.draws >= 1500 ? BHeavy : gpu.cur.draws >= 800 ? BMid : BLight;
    gpu.cur.frames = 1;
    {
        std::scoped_lock lk{shared.mu};
        shared.tot[b].Add(gpu.cur);
        auto& keys = shared.keys[b];
        for (const auto& [k, a] : gpu.cur_keys) {
            auto& d = keys[k];
            d.vs = a.vs, d.ps = a.ps;
            d.draws += a.draws, d.ns += a.ns, d.same_state += a.same_state;
            d.same_all += a.same_all, d.frames += 1;
        }
    }
    gpu.cur = {};
    gpu.cur_keys.clear();
    std::swap(gpu.prev_sigs, gpu.cur_sigs);
    gpu.cur_sigs.clear();
}

inline void Record(bool compute, u64 vs, u64 ps, u64 sig, u64 ns) {
    const u64 f = Perf::gpu_frame.load(std::memory_order_relaxed);
    if (f != gpu.frame) {
        if (gpu.frame != ~u64{0}) {
            FinishFrame();
        }
        gpu.frame = f;
    }
    const bool same_state = gpu.prev_sigs.contains(sig);
    const bool changed = d_stream_new != 0 || d_uploads != 0 || d_tex_uploads != 0;
    const bool same_all = same_state && !changed;
    gpu.cur_sigs.insert(sig);
    auto& c = gpu.cur;
    (compute ? c.disp : c.draws) += 1;
    c.ns += ns;
    c.same_state += same_state;
    c.same_all += same_all;
    c.ch_stream += d_stream_new != 0;
    c.ch_upload += d_uploads != 0;
    c.ch_tex += d_tex_uploads != 0;
    if (same_all) {
        ++gpu.run;
    } else {
        CloseRun();
    }
    const u64 key = compute ? (vs ^ 0x9E3779B97F4A7C15ull) : (vs * 0x100000001B3ull ^ ps);
    auto& a = gpu.cur_keys[key];
    a.vs = vs;
    a.ps = compute ? ~u64{0} : ps;
    a.draws += 1;
    a.ns += ns;
    a.same_state += same_state;
    a.same_all += same_all;
}

/// Open at the top of Draw / DispatchDirect; Arm() once the draw is bound; records on exit.
struct Scope {
    u64 t0 = 0;
    bool armed = false, compute = false;
    u64 vs = 0, ps = 0, sig = 0;
    Scope() {
        if (on) {
            active = true;
            d_stream_new = d_uploads = d_tex_uploads = 0;
            t0 = Perf::ProfNow();
        }
    }
    void Arm(bool compute_, u64 vs_, u64 ps_, u64 sig_) {
        armed = true, compute = compute_, vs = vs_, ps = ps_, sig = sig_;
    }
    ~Scope() {
        if (on) {
            if (armed) {
                Record(compute, vs, ps, sig, Perf::ProfNow() - t0);
            }
            active = false;
        }
    }
};

inline std::string Pct(u64 a, u64 b) {
    return b ? fmt::format("{:.0f}%", 100.0 * double(a) / double(b)) : "-";
}

/// One-line cumulative summary per bucket (diag sampler thread).
inline std::string Summary() {
    std::scoped_lock lk{shared.mu};
    std::string s;
    for (int b = BHeavy; b >= 0; --b) {
        const auto& t = shared.tot[b];
        if (t.frames == 0) {
            continue;
        }
        const u64 n = t.draws + t.disp;
        const double pf = 1.0 / double(t.frames);
        fmt::format_to(std::back_inserter(s),
                       "{}{}: {} frames, {:.0f} draws + {:.0f} disp/frame, {:.1f} ms/frame recorded, "
                       "same state {}, same state+data {}, in runs>=16 {}, new data: stream {} "
                       "upload {} texture {}",
                       s.empty() ? "" : " | ", BucketNames[b], t.frames, double(t.draws) * pf,
                       double(t.disp) * pf, double(t.ns) * pf / 1e6, Pct(t.same_state, n),
                       Pct(t.same_all, n), Pct(t.run_draws16, n), Pct(t.ch_stream, n),
                       Pct(t.ch_upload, n), Pct(t.ch_tex, n));
    }
    return s;
}

/// Rewrites the per-shader table (top 40 by recorded time) for the heavy and mid buckets.
inline void WriteTable(const std::filesystem::path& path) {
    std::vector<std::pair<int, std::vector<Agg>>> lists;
    Totals tots[BCount];
    {
        std::scoped_lock lk{shared.mu};
        for (int b = BHeavy; b >= BMid; --b) {
            std::vector<Agg> v;
            v.reserve(shared.keys[b].size());
            for (const auto& [k, a] : shared.keys[b]) {
                v.push_back(a);
            }
            lists.emplace_back(b, std::move(v));
        }
        std::copy(std::begin(shared.tot), std::end(shared.tot), tots);
    }
    std::ofstream out(path);
    if (!out) {
        return;
    }
    out << "nhlport stage 12a draw census (cumulative). kind: gfx = draw (vs/ps program hashes), "
           "cs = dispatch (cs hash). Columns per frame of the bucket.\n";
    for (auto& [b, v] : lists) {
        const auto& t = tots[b];
        if (t.frames == 0) {
            continue;
        }
        std::sort(v.begin(), v.end(), [](const Agg& x, const Agg& y) { return x.ns > y.ns; });
        const double pf = 1.0 / double(t.frames);
        out << fmt::format("\n== {} ({} frames, {:.0f} draws + {:.0f} disp/frame, {:.2f} ms/frame "
                           "recorded, {} shader keys)\n",
                           BucketNames[b], t.frames, double(t.draws) * pf, double(t.disp) * pf,
                           double(t.ns) * pf / 1e6, v.size());
        out << "rank kind vs_or_cs           ps                 draws/fr  us/fr  time%  "
               "same_state same_all in_frames\n";
        double cum = 0;
        for (size_t i = 0; i < v.size() && i < 40; ++i) {
            const auto& a = v[i];
            const double share = t.ns ? 100.0 * double(a.ns) / double(t.ns) : 0.0;
            cum += share;
            out << fmt::format("{:4} {:4} {:016x}   {:16} {:8.1f} {:6.0f} {:5.1f}% {:>10} {:>8} "
                               "{:>8} (cum {:.0f}%)\n",
                               i + 1, a.ps == ~u64{0} ? "cs" : "gfx", a.vs,
                               a.ps == ~u64{0} ? std::string("-") : fmt::format("{:016x}", a.ps),
                               double(a.draws) * pf, double(a.ns) * pf / 1e3, share,
                               Pct(a.same_state, a.draws), Pct(a.same_all, a.draws),
                               Pct(a.frames, t.frames), cum);
        }
    }
}

} // namespace VideoCore::Census
