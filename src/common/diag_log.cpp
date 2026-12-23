// SPDX-FileCopyrightText: Copyright 2026 nhlport
// SPDX-License-Identifier: GPL-2.0-or-later

#ifdef _WIN32
#define PSAPI_VERSION 2
#include <windows.h>
#include <psapi.h>
#include <tlhelp32.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#ifdef __linux__
#include <sys/sysinfo.h>
#include <unistd.h>
#endif

#include "common/decoder.h"
#include "common/diag_log.h"
#include "common/logging/log.h"
#include "common/path_util.h"
#include "common/thread.h"
#include "video_core/perf_counters.h"
#include "video_core/speed_switch.h"
#include "video_core/draw_census.h" // nhlport stage 12a

namespace Diag {

namespace {

using Clock = std::chrono::steady_clock;

constexpr u32 TimelineRing = 4096;
constexpr u32 RecentFrames = 120;
constexpr size_t WorstFrames = 24;

/// One logging call site (file:line) with its message count.
struct LogSite {
    std::string cls;
    int level;
    std::string file;
    int line;
    std::string func;
    u64 count = 0;
    u64 reported = 0; ///< count at the last summary (to list "new" messages)
    std::string first;
    std::string last;
};

/// Compact per-frame record kept for the "worst frames" list of the final summary.
struct FrameRec {
    u64 frame = 0;
    double t_s = 0;
    double dt_ms = 0;
    double pipe_ms = 0;
    double stall_ms = 0;
    double rb_wait_ms = 0;
    double gpu_busy_ms = 0;
    double gpu_thr_ms = 0;
    double jobs_ms = 0;
    u32 pipes = 0;
    u32 readbacks = 0;
    u32 img_new = 0;
    u32 inval = 0;
    u32 file_kb = 0;
    u32 scene_w = 0;
    u32 scene_h = 0;
    char flags[16]{};
};

struct MarkerRec {
    double t_s;
    u64 frame;
    u64 gpu_frame;
    std::string note;
};

/// A thread of the process as seen by the sampler.
struct ThreadSample {
    u32 tid = 0;
    std::string name;
    void* handle = nullptr;
    u64 cpu_100ns = 0; ///< cumulative kernel+user time at the last sample
    double pct = 0;    ///< CPU use over the last sampling interval (100 = one core)
    bool alive = true;
    bool generic_name = true;
};

/// Threads whose CPU time is tracked per frame (present thread), by role.
enum KeySlot : u8 { SlotGpu, SlotPresent, SlotSim, SlotRender, SlotJobs, SlotCount };

struct KeyThread {
    void* handle = nullptr;
    u32 tid = 0;
    u8 slot = 0;
    u64 last_100ns = 0;
};

/// Snapshot of every counter the per-frame row and the summaries are derived from.
struct Counters {
    u64 gpu_frame, gfx_submits, asc_submits, draws, dispatches, skip_nopipe, skip_bind, pipes,
        pipe_ns, shaders, shader_ns, gpu_waits, stall_ns, readbacks, rb_bytes, rb_wait_ns, rb_cpu_w,
        rb_cpu_r, vk_submits, lat_ns, lat_count, busy_ns, img_new, img_freed, tc_expand, tc_depth,
        tc_overlap, tc_incompat, cpu_inval, cp_inval, gpu_inval, refresh, refresh_bytes, streamed,
        snapshots, render_passes, file_opens, file_reads, file_bytes, audio_out, audio_wait_ns,
        threads_created, flip_full, swap_recreates, cs_meta_clear, cs_image_copy, cs_image_clear,
        cs_hle, unmaps, unmap_sync, unmap_skip, unmap_wait_ns;
    // nhlport draw-phase profiler (filled after the designated initializers in Snapshot)
    u64 prof_draws, prof_ind, prof_disp;
    std::array<u64, VideoCore::Perf::ProfPhaseCount> prof;
    std::array<u64, VideoCore::Perf::ProfSubCount> sub;
    u64 stream_n, stream_bytes, arena_n;
    std::array<u64, VideoCore::Perf::PipeSubCount> pipe; // stage 10a
    u64 pipe_calls, pipe_hit, pipe_miss;
    std::array<u64, VideoCore::Perf::SpecCountN> spec; // stage 10b
    std::array<u64, VideoCore::Perf::BiCountN> bufin;  // stage 11a
    u64 dt_draws, dt_waits, dt_wait_ns, dt_full, dt_busy_ns; // draw recorder thread
    u64 sw_finds, sw_long, sw_shelf_diff, sw_memo_hit, sw_memo_miss, sw_memo_diff; // speed_switch.h
};

/// A compute dispatch kind replaced by an emulator fast path (one entry per kind + shader).
struct ShortcutRec {
    std::string kind;
    u64 hash = 0;
    u64 count = 0;
    std::string details; ///< of the first occurrence
};

Counters Snapshot() {
    namespace P = VideoCore::Perf;
    const auto ld = [](const std::atomic<u64>& a) { return a.load(std::memory_order_relaxed); };
    u64 freed = 0;
    for (const auto& f : P::tc_free) {
        freed += ld(f);
    }
    Counters c{
        .gpu_frame = ld(P::gpu_frame),
        .gfx_submits = ld(C::guest_gfx_submits),
        .asc_submits = ld(C::guest_asc_submits),
        .draws = ld(P::draws),
        .dispatches = ld(P::dispatches),
        .skip_nopipe = ld(P::draw_skip_pipeline),
        .skip_bind = ld(P::draw_skip_bind),
        .pipes = ld(C::pipeline_compiles),
        .pipe_ns = ld(C::pipeline_compile_ns),
        .shaders = ld(C::shader_compiles),
        .shader_ns = ld(C::shader_compile_ns),
        .gpu_waits = ld(P::gpu_waits),
        .stall_ns = ld(P::gpu_stall_ns),
        .readbacks = ld(P::readback_calls),
        .rb_bytes = ld(P::readback_bytes),
        .rb_wait_ns = ld(C::readback_wait_ns),
        .rb_cpu_w = ld(C::readback_cpu_write),
        .rb_cpu_r = ld(C::readback_cpu_read),
        .vk_submits = ld(C::vk_submits),
        .lat_ns = ld(C::gpu_lat_ns),
        .lat_count = ld(C::gpu_lat_count),
        .busy_ns = ld(C::gpu_busy_ns),
        .img_new = ld(P::tc_created),
        .img_freed = freed,
        .tc_expand = ld(P::tc_expand),
        .tc_depth = ld(P::tc_depth_recreate),
        .tc_overlap = ld(P::tc_overlap),
        .tc_incompat = ld(P::tc_incompatible),
        .cpu_inval = ld(C::tc_cpu_inval),
        .cp_inval = ld(C::tc_cp_inval),
        .gpu_inval = ld(C::tc_gpu_inval),
        .refresh = ld(C::tc_refresh),
        .refresh_bytes = ld(C::tc_refresh_bytes),
        .streamed = ld(P::streamed_images),
        .snapshots = ld(C::tc_snapshots),
        .render_passes = ld(C::render_passes),
        .file_opens = ld(C::file_opens),
        .file_reads = ld(C::file_reads),
        .file_bytes = ld(C::file_read_bytes),
        .audio_out = ld(C::audio_outputs),
        .audio_wait_ns = ld(C::audio_wait_ns),
        .threads_created = ld(C::guest_threads_created),
        .flip_full = ld(C::flip_queue_full),
        .swap_recreates = ld(C::swapchain_recreates),
        .cs_meta_clear = ld(C::cs_meta_clear),
        .cs_image_copy = ld(C::cs_image_copy),
        .cs_image_clear = ld(C::cs_image_clear),
        .cs_hle = ld(C::cs_hle),
        .unmaps = ld(C::unmap_calls),
        .unmap_sync = ld(C::unmap_synced),
        .unmap_skip = ld(C::unmap_skipped),
        .unmap_wait_ns = ld(C::unmap_wait_ns),
        .prof_draws = ld(P::prof_draws),
        .prof_ind = ld(P::prof_indirect),
        .prof_disp = ld(P::prof_dispatch),
        .prof = {},
        .sub = {},
        .stream_n = ld(P::prof_stream_n),
        .stream_bytes = ld(P::prof_stream_bytes),
        .arena_n = ld(P::prof_arena_n),
        .pipe = {},
        .pipe_calls = ld(P::pipe_calls),
        .pipe_hit = ld(P::pipe_memo_hit),
        .pipe_miss = ld(P::pipe_memo_miss),
    };
    for (u32 i = 0; i < P::PipeSubCount; ++i) {
        c.pipe[i] = ld(P::pipe_sub_ns[i]);
    }
    for (u32 i = 0; i < P::SpecCountN; ++i) {
        c.spec[i] = ld(P::spec_count[i]);
    }
    for (u32 i = 0; i < P::BiCountN; ++i) {
        c.bufin[i] = ld(P::bufin[i]);
    }
    c.dt_draws = ld(P::dt_draws);
    c.dt_waits = ld(P::dt_waits);
    c.dt_wait_ns = ld(P::dt_wait_ns);
    c.dt_full = ld(P::dt_full);
    c.dt_busy_ns = ld(P::dt_busy_ns);
    namespace Sw = VideoCore::Speed;
    c.sw_finds = ld(Sw::finds);
    c.sw_long = ld(Sw::finds_long);
    c.sw_shelf_diff = ld(Sw::shelf_diff);
    c.sw_memo_hit = ld(Sw::memo_hit);
    c.sw_memo_miss = ld(Sw::memo_miss);
    c.sw_memo_diff = ld(Sw::memo_diff);
    for (u32 i = 0; i < P::ProfPhaseCount; ++i) {
        c.prof[i] = ld(P::prof_ns[i]);
    }
    for (u32 i = 0; i < P::ProfSubCount; ++i) {
        c.sub[i] = ld(P::prof_sub_ns[i]);
    }
    return c;
}

struct State {
    std::atomic<bool> enabled{false};
    std::atomic<bool> initialized{false};
    std::atomic<bool> shutdown_done{false};
    bool frames_csv = true;
    double interval_s = 10.0;
    Clock::time_point t0{};

    std::FILE* log = nullptr;
    std::FILE* frames = nullptr;
    std::FILE* threads = nullptr;
    std::timed_mutex log_mutex;

    std::mutex info_mutex;
    std::vector<std::pair<std::string, std::string>> pending_info;

    std::mutex sites_mutex;
    std::unordered_map<u64, LogSite> sites;

    // Frame statistics (present thread writes, sampler reads under frame_mutex).
    std::mutex frame_mutex;
    std::string frames_buf;
    std::vector<float> dts;
    u64 frame_no = 0;
    size_t window_begin = 0; ///< index into dts where the current summary window starts
    std::array<float, RecentFrames> recent{};
    u32 recent_pos = 0;
    float median_ms = 16.7f;
    std::vector<FrameRec> worst;
    std::vector<MarkerRec> markers;
    u32 stutters_in_window = 0;
    u32 stutter_events_in_window = 0;
    Clock::time_point last_drop_event{};
    Counters prev_frame{};
    Counters prev_summary{};
    bool have_prev_frame = false;
    u64 last_scene = 0;
    u64 last_window = 0;
    u64 prev_proc_100ns = 0;
    u64 prev_page_faults = 0;

    // GPU-thread render pass tracking of the current GPU frame.
    std::array<u64, 32> rp_sizes{};
    u32 rp_count = 0;
    u32 rp_in_frame = 0;
    u64 largest_depth = 0;
    u64 largest_any = 0;
    std::atomic<u64> scene_packed{0};
    std::atomic<u32> rt_sizes{0};
    std::atomic<u32> rp_last_frame{0};
    std::mutex res_mutex;
    std::map<u64, u64> res_hist; ///< packed size -> GPU frames
    std::map<u64, u64> res_hist_reported;

    // nhlport stage 14a/14b: draws per pass kind in the current GPU frame (GPU thread only;
    // the finished row goes to passes_buf under frame_mutex). Kind key = (w << 40) | (h << 24) |
    // (has_depth << 8) | colour attachment count.
    struct PassKind {
        u64 key;
        u32 draws;
        u32 regs_depth_only; ///< draws the stage 14b register check calls depth-only
        u64 reg;             ///< depth buffer size from the registers ((w << 32) | h), first draw
        u64 ns;              ///< stage 14c: GPU-thread draw time credited to this kind
    };
    std::FILE* passes = nullptr;
    std::string passes_buf;
    std::array<PassKind, 24> pass_kinds{};
    u32 pass_kind_count = 0;
    u32 pass_overflow = 0;
    u32 pass_skipped = 0;
    u32 pass_kept_clear = 0;
    std::vector<u64> pass_seen; ///< kinds already described in the diag log
    std::atomic<u64> skip_total{0};
    std::atomic<u64> skip_kept_total{0};
    // nhlport stage 14c (GPU thread unless noted)
    u32 pass_cur = ~0u;      ///< pass_kinds index NotePassDraw used last (timer attribution)
    u64 pass_unattr_ns = 0;  ///< draw time with no pass kind (filtered/skipped draws, overflow)
    u32 pass_warm = 0;       ///< draws kept by the warm-up this frame
    u32 pass_cskipped = 0;   ///< draws dropped by NHLPORT_SKIP_CPASS this frame
    u32 warm_log_lines = 0;
    std::atomic<u64> warm_total{0};
    std::atomic<u64> cskip_total{0};
    std::atomic<u64> ckept_total{0};
    struct DrawAgg {
        u64 draws = 0, frames = 0, first_frame = 0, last_frame = 0, idx_sum = 0, idx_draws = 0;
        u32 idx_min = ~0u, idx_max = 0;
        u64 indexed = 0, indirect = 0, skipped = 0;
    };
    std::mutex ds_mutex; ///< guards the drawstats fields below (GPU thread + shutdown)
    std::filesystem::path ds_path; ///< nhl24_passdraws.csv; empty = NHLPORT_PASS_DRAWSTATS off
    std::map<std::pair<u64, u64>, DrawAgg> ds;
    std::array<u64, 7> ds_hist{}; ///< index counts <=6, <=36, <=300, <=3000, <=30000, more, indirect
    u64 ds_frames = 0, ds_last_frame = ~u64{0}, ds_last_dump = 0;

    // Compute dispatches replaced by fast paths.
    std::mutex shortcut_mutex;
    std::map<std::string, ShortcutRec> shortcuts;

    // Markers.
    std::atomic<u32> marker_flag{0};
    std::atomic<u32> marker_shots{0};
    u32 marker_count = 0;

    // Probes.
    std::mutex probe_mutex;
    VramProbe vram_probe;
    GuestMemProbe guest_probe;
    WindowProbe window_probe;
    HostCacheProbe host_cache_probe;
    GpuRefreshProbe gpu_refresh_probe;
    ScanRegionsProbe scan_probe; // nhlport memory scanner
    std::thread gpu_poll;
    std::atomic<bool> gpu_poll_stop{false};

    // Audio starvation detection (present thread only).
    double last_audio_t = -1.0;
    bool audio_started = false;

    // Threads.
    std::mutex kt_mutex;
    std::vector<KeyThread> key_threads;
    std::vector<ThreadSample> thread_samples; ///< sampler-owned
    Clock::time_point last_thread_sample{};

    // GPU timeline.
    std::array<std::atomic<s64>, TimelineRing> submit_ns{};
    std::mutex tl_mutex;
    s64 last_complete_ns = 0;

    // Sampler thread.
    std::thread sampler;
    std::mutex sampler_mutex;
    std::condition_variable sampler_cv;
    bool sampler_stop = false;
    bool sampler_exited = false;
};

State& S() {
    static State state;
    return state;
}

s64 NowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch())
        .count();
}

double Seconds(const State& s) {
    return std::chrono::duration<double>(Clock::now() - s.t0).count();
}

std::FILE* OpenFile(const std::filesystem::path& path) {
#ifdef _WIN32
    return _wfopen(path.c_str(), L"wb");
#else
    return std::fopen(path.c_str(), "wb");
#endif
}

/// Writes a line to the diag log (already formatted, without the timestamp).
void WriteLine(State& s, std::string_view line) {
    if (!s.log) {
        return;
    }
    std::unique_lock lk{s.log_mutex, std::defer_lock};
    if (!lk.try_lock_for(std::chrono::seconds(2))) {
        return;
    }
    std::fwrite(line.data(), 1, line.size(), s.log);
    std::fputc('\n', s.log);
}

void WriteStamped(State& s, const char* category, std::string_view message) {
    WriteLine(s, fmt::format("[{:9.3f}] {}: {}", Seconds(s), category, message));
}

std::string TimeString() {
    const auto now = std::chrono::system_clock::now();
    const std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    char buf[64];
    std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm);
    return buf;
}

constexpr const char* FramesHeader =
    "frame,t_s,dt_ms,gpu_frame,gfx_submits,asc_submits,draws,dispatches,skip_nopipe,skip_bind,"
    "pipes,pipe_ms,shaders,shader_ms,gpu_waits,stall_ms,readbacks,rb_kb,rb_wait_ms,rb_cpu_w,"
    "rb_cpu_r,vk_submits,gpu_lat_ms,gpu_lat_max_ms,gpu_busy_ms,img_new,img_freed,img_live,"
    "tc_expand,tc_depth_rec,tc_overlap,tc_incompat,cpu_inval,cp_inval,gpu_inval,refresh,"
    "refresh_kb,streamed,snapshots,scene_w,scene_h,rt_sizes,render_passes,vo_w,vo_h,win_w,win_h,"
    "flip_pending,file_reads,file_kb,audio_out,audio_wait_ms,cpu_ms,gpu_thr_ms,present_ms,sim_ms,"
    "render_ms,jobs_ms,page_faults,cs_meta_clear,cs_image_copy,cs_image_clear,cs_hle,"
    "p_pop,p_filter,p_pipeline,p_targets,p_buffers,p_textures,p_dma,p_begin,p_vertex,p_barrier,"
    "p_desc,p_dynamic,p_renderpass,p_cmd,p_reset,p_indirect,p_dispatch,p_draws,p_ind_n,p_disp_n,"
    "s_tgt_find,s_tex_find,s_tex_view,s_tex_transit,s_buf_stream,s_buf_arena,s_buf_special,"
    "s_buf_inval,s_buf_access,stream_n,stream_kb,"
    "pp_key,pp_rtinfo,pp_spec,pp_key2,pp_lookup,pp_calls,pp_memo_hit,pp_memo_miss,"
    "flags,dt_draws,dt_waits,dt_wait_ms,dt_full,dt_busy_ms,"
    "sw_finds,sw_long,sw_shelf_diff,sw_memo_hit,sw_memo_miss,sw_memo_diff,sw_state";

u8 SlotFor(std::string_view name, bool& is_key) {
    is_key = true;
    if (name == "shadPS4:GpuCommandProcessor" || name == "shadPS4:GpuComm") {
        return SlotGpu;
    }
    if (name == "shadPS4:PresentThread" || name == "shadPS4:Present") {
        return SlotPresent;
    }
    if (name == "GameSimulationLoop" || name == "GameSimulationL") {
        return SlotSim;
    }
    if (name == "RenderLoop") {
        return SlotRender;
    }
    if (name.starts_with("Job") && name.size() <= 5) {
        return SlotJobs;
    }
    is_key = false;
    return 0;
}

#ifdef _WIN32
u64 FileTimeTo100ns(const FILETIME& ft) {
    return (u64(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
}

u64 ThreadCpu100ns(HANDLE h) {
    FILETIME c, e, k, u;
    if (!GetThreadTimes(h, &c, &e, &k, &u)) {
        return 0;
    }
    return FileTimeTo100ns(k) + FileTimeTo100ns(u);
}

u64 ProcessCpu100ns() {
    FILETIME c, e, k, u;
    if (!GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u)) {
        return 0;
    }
    return FileTimeTo100ns(k) + FileTimeTo100ns(u);
}

std::string ThreadDescription(HANDLE h) {
    PWSTR desc = nullptr;
    std::string name;
    if (SUCCEEDED(GetThreadDescription(h, &desc)) && desc) {
        const int len = WideCharToMultiByte(CP_UTF8, 0, desc, -1, nullptr, 0, nullptr, nullptr);
        if (len > 1) {
            name.resize(size_t(len) - 1);
            WideCharToMultiByte(CP_UTF8, 0, desc, -1, name.data(), len, nullptr, nullptr);
        }
        LocalFree(desc);
    }
    return name;
}

/// Refreshes the thread list and the per-thread CPU percentages (sampler thread).
void SampleThreads(State& s) {
    const auto now = Clock::now();
    const double interval =
        s.last_thread_sample == Clock::time_point{}
            ? 0.0
            : std::chrono::duration<double>(now - s.last_thread_sample).count();
    s.last_thread_sample = now;

    const DWORD pid = GetCurrentProcessId();
    const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        THREADENTRY32 te{};
        te.dwSize = sizeof(te);
        if (Thread32First(snap, &te)) {
            do {
                if (te.th32OwnerProcessID != pid) {
                    continue;
                }
                const auto it = std::find_if(s.thread_samples.begin(), s.thread_samples.end(),
                                             [&](const ThreadSample& t) {
                                                 return t.tid == te.th32ThreadID;
                                             });
                if (it != s.thread_samples.end()) {
                    continue;
                }
                const HANDLE h = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, te.th32ThreadID);
                if (!h) {
                    continue;
                }
                ThreadSample ts{};
                ts.tid = te.th32ThreadID;
                ts.handle = h;
                ts.name = ThreadDescription(h);
                ts.generic_name = ts.name.empty();
                if (ts.generic_name) {
                    ts.name = fmt::format("tid {}", ts.tid);
                }
                ts.cpu_100ns = ThreadCpu100ns(h);
                s.thread_samples.push_back(std::move(ts));
            } while (Thread32Next(snap, &te));
        }
        CloseHandle(snap);
    }

    for (auto& t : s.thread_samples) {
        if (!t.alive) {
            continue;
        }
        DWORD code = 0;
        if (GetExitCodeThread(t.handle, &code) && code != STILL_ACTIVE) {
            t.alive = false;
            t.pct = 0;
            continue;
        }
        if (t.generic_name) {
            // Guest threads are named shortly after creation.
            auto name = ThreadDescription(t.handle);
            if (!name.empty()) {
                t.name = std::move(name);
                t.generic_name = false;
            }
        }
        const u64 cpu = ThreadCpu100ns(t.handle);
        t.pct = interval > 0 ? double(cpu - t.cpu_100ns) / (interval * 1e7) * 100.0 : 0.0;
        t.cpu_100ns = cpu;
    }

    // Key threads for the per-frame columns.
    std::vector<KeyThread> keys;
    for (const auto& t : s.thread_samples) {
        if (!t.alive) {
            continue;
        }
        bool is_key = false;
        const u8 slot = SlotFor(t.name, is_key);
        if (!is_key) {
            continue;
        }
        KeyThread kt{};
        kt.handle = t.handle;
        kt.tid = t.tid;
        kt.slot = slot;
        kt.last_100ns = 0;
        keys.push_back(kt);
    }
    {
        std::scoped_lock lk{s.kt_mutex};
        // Keep the per-thread baselines of threads that are already tracked.
        for (auto& k : keys) {
            const auto it = std::find_if(s.key_threads.begin(), s.key_threads.end(),
                                         [&](const KeyThread& o) { return o.tid == k.tid; });
            k.last_100ns = it != s.key_threads.end() ? it->last_100ns : ThreadCpu100ns(k.handle);
        }
        s.key_threads = std::move(keys);
    }
}

/// Present thread: CPU time (ms) consumed by each key role since the previous frame.
void SampleKeyThreads(State& s, double out_ms[SlotCount]) {
    for (u32 i = 0; i < SlotCount; ++i) {
        out_ms[i] = 0;
    }
    std::scoped_lock lk{s.kt_mutex};
    for (auto& k : s.key_threads) {
        const u64 cpu = ThreadCpu100ns(k.handle);
        if (cpu > k.last_100ns) {
            out_ms[k.slot] += double(cpu - k.last_100ns) / 1e4;
        }
        k.last_100ns = cpu;
    }
}

struct ProcMem {
    u64 working_set = 0;
    u64 private_bytes = 0;
    u64 page_faults = 0;
};

ProcMem ProcessMemory() {
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    ProcMem m{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc),
                             sizeof(pmc))) {
        m.working_set = pmc.WorkingSetSize;
        m.private_bytes = pmc.PrivateUsage;
        m.page_faults = pmc.PageFaultCount;
    }
    return m;
}

std::string SystemSummary() {
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    GlobalMemoryStatusEx(&ms);
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    return fmt::format("logical cpus {}, physical RAM {} MB ({} MB free at start)",
                       si.dwNumberOfProcessors, ms.ullTotalPhys >> 20, ms.ullAvailPhys >> 20);
}
#elif defined(__linux__)
struct LinuxProcStat {
    u64 cpu_ticks = 0;
    u64 page_faults = 0;
};

std::optional<LinuxProcStat> ReadLinuxProcStat(const std::filesystem::path& path) {
    std::ifstream file{path};
    std::string line;
    if (!std::getline(file, line)) {
        return std::nullopt;
    }
    const auto name_end = line.rfind(')');
    if (name_end == std::string::npos || name_end + 2 >= line.size()) {
        return std::nullopt;
    }

    char state;
    s64 ppid, pgrp, session, tty, foreground_group;
    u64 flags, minor_faults, child_minor_faults, major_faults, child_major_faults, user_ticks,
        system_ticks;
    std::istringstream fields{line.substr(name_end + 2)};
    if (!(fields >> state >> ppid >> pgrp >> session >> tty >> foreground_group >> flags >>
          minor_faults >> child_minor_faults >> major_faults >> child_major_faults >> user_ticks >>
          system_ticks)) {
        return std::nullopt;
    }
    return LinuxProcStat{
        .cpu_ticks = user_ticks + system_ticks,
        .page_faults = minor_faults + major_faults,
    };
}

u64 LinuxTicksTo100ns(u64 ticks) {
    static const u64 ticks_per_second = [] {
        const long value = sysconf(_SC_CLK_TCK);
        return value > 0 ? static_cast<u64>(value) : 100u;
    }();
    return ticks * 10'000'000 / ticks_per_second;
}

u64 ThreadCpu100ns(u32 tid) {
    const auto stat =
        ReadLinuxProcStat(std::filesystem::path{"/proc/self/task"} / std::to_string(tid) / "stat");
    return stat ? LinuxTicksTo100ns(stat->cpu_ticks) : 0;
}

u64 ProcessCpu100ns() {
    timespec cpu_time{};
    if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &cpu_time) != 0) {
        return 0;
    }
    return u64(cpu_time.tv_sec) * 10'000'000 + u64(cpu_time.tv_nsec) / 100;
}

std::string LinuxThreadName(u32 tid) {
    std::ifstream file{std::filesystem::path{"/proc/self/task"} / std::to_string(tid) / "comm"};
    std::string name;
    std::getline(file, name);
    return name.empty() ? fmt::format("tid {}", tid) : name;
}

void SampleThreads(State& s) {
    const auto now = Clock::now();
    const double interval = s.last_thread_sample == Clock::time_point{}
                                ? 0.0
                                : std::chrono::duration<double>(now - s.last_thread_sample).count();
    s.last_thread_sample = now;

    for (auto& thread : s.thread_samples) {
        thread.alive = false;
        thread.pct = 0;
    }

    std::error_code ec;
    const std::filesystem::path task_dir{"/proc/self/task"};
    for (std::filesystem::directory_iterator it{task_dir, ec}, end; !ec && it != end;
         it.increment(ec)) {
        const std::string filename = it->path().filename().string();
        char* parse_end = nullptr;
        const unsigned long parsed_tid = std::strtoul(filename.c_str(), &parse_end, 10);
        if (!parse_end || *parse_end != '\0' || parsed_tid > std::numeric_limits<u32>::max()) {
            continue;
        }
        const u32 tid = static_cast<u32>(parsed_tid);
        const u64 cpu = ThreadCpu100ns(tid);
        auto existing =
            std::find_if(s.thread_samples.begin(), s.thread_samples.end(),
                         [tid](const ThreadSample& thread) { return thread.tid == tid; });
        if (existing == s.thread_samples.end()) {
            ThreadSample thread{};
            thread.tid = tid;
            thread.name = LinuxThreadName(tid);
            thread.generic_name = thread.name.starts_with("tid ");
            thread.cpu_100ns = cpu;
            s.thread_samples.push_back(std::move(thread));
            continue;
        }
        existing->alive = true;
        if (existing->generic_name) {
            existing->name = LinuxThreadName(tid);
            existing->generic_name = existing->name.starts_with("tid ");
        }
        existing->pct = interval > 0 && cpu >= existing->cpu_100ns
                            ? double(cpu - existing->cpu_100ns) / (interval * 1e7) * 100.0
                            : 0.0;
        existing->cpu_100ns = cpu;
    }

    std::vector<KeyThread> keys;
    for (const auto& thread : s.thread_samples) {
        if (!thread.alive) {
            continue;
        }
        bool is_key = false;
        const u8 slot = SlotFor(thread.name, is_key);
        if (is_key) {
            keys.push_back(KeyThread{.tid = thread.tid, .slot = slot});
        }
    }
    {
        std::scoped_lock lock{s.kt_mutex};
        for (auto& key : keys) {
            const auto previous =
                std::find_if(s.key_threads.begin(), s.key_threads.end(),
                             [&](const KeyThread& old) { return old.tid == key.tid; });
            key.last_100ns =
                previous != s.key_threads.end() ? previous->last_100ns : ThreadCpu100ns(key.tid);
        }
        s.key_threads = std::move(keys);
    }
}

void SampleKeyThreads(State& s, double out_ms[SlotCount]) {
    for (u32 i = 0; i < SlotCount; ++i) {
        out_ms[i] = 0;
    }
    std::scoped_lock lock{s.kt_mutex};
    for (auto& key : s.key_threads) {
        const u64 cpu = ThreadCpu100ns(key.tid);
        if (cpu > key.last_100ns) {
            out_ms[key.slot] += double(cpu - key.last_100ns) / 1e4;
        }
        key.last_100ns = cpu;
    }
}

struct ProcMem {
    u64 working_set = 0;
    u64 private_bytes = 0;
    u64 page_faults = 0;
};

ProcMem ProcessMemory() {
    ProcMem memory{};
    std::ifstream status{"/proc/self/status"};
    std::string line;
    while (std::getline(status, line)) {
        const auto read_kb = [&](std::string_view prefix, u64& value) {
            if (!line.starts_with(prefix)) {
                return;
            }
            std::istringstream number{line.substr(prefix.size())};
            u64 kb = 0;
            if (number >> kb) {
                value += kb << 10;
            }
        };
        read_kb("VmRSS:", memory.working_set);
        read_kb("RssAnon:", memory.private_bytes);
        read_kb("VmSwap:", memory.private_bytes);
    }
    if (const auto stat = ReadLinuxProcStat("/proc/self/stat")) {
        memory.page_faults = stat->page_faults;
    }
    return memory;
}

std::string SystemSummary() {
    struct sysinfo info{};
    if (sysinfo(&info) != 0) {
        return fmt::format("logical cpus {}", std::thread::hardware_concurrency());
    }
    const u64 total = u64(info.totalram) * info.mem_unit;
    const u64 available = u64(info.freeram + info.bufferram) * info.mem_unit;
    return fmt::format("logical cpus {}, physical RAM {} MB ({} MB free at start)",
                       std::thread::hardware_concurrency(), total >> 20, available >> 20);
}
#else
void SampleThreads(State&) {}
void SampleKeyThreads(State&, double out_ms[SlotCount]) {
    for (u32 i = 0; i < SlotCount; ++i) {
        out_ms[i] = 0;
    }
}
u64 ProcessCpu100ns() {
    return 0;
}
struct ProcMem {
    u64 working_set = 0;
    u64 private_bytes = 0;
    u64 page_faults = 0;
};
ProcMem ProcessMemory() {
    return {};
}
std::string SystemSummary() {
    return "n/a";
}
#endif

std::string Dim(u64 packed) {
    return fmt::format("{}x{}", u32(packed >> 32), u32(packed & 0xffffffffu));
}

/// Percentile of a sorted vector (p in 0..100).
float Pct(const std::vector<float>& sorted, double p) {
    if (sorted.empty()) {
        return 0.f;
    }
    const size_t idx = std::min(sorted.size() - 1, size_t(p / 100.0 * double(sorted.size())));
    return sorted[idx];
}

std::string ThreadTable(State& s, size_t max_rows) {
    std::vector<const ThreadSample*> rows;
    for (const auto& t : s.thread_samples) {
        if (t.alive && t.pct >= 0.5) {
            rows.push_back(&t);
        }
    }
    std::sort(rows.begin(), rows.end(),
              [](const ThreadSample* a, const ThreadSample* b) { return a->pct > b->pct; });
    double total = 0;
    for (const auto& t : s.thread_samples) {
        total += t.alive ? t.pct : 0;
    }
    std::string out = fmt::format("threads (total {:.0f}%):", total);
    for (size_t i = 0; i < rows.size() && i < max_rows; ++i) {
        out += fmt::format(" {} {:.0f}%", rows[i]->name, rows[i]->pct);
    }
    return out;
}

// ---- nhlport stage 7: core / power / timer diagnostics -----------------------------------------
std::atomic<u64> g_core_hist[64]{};
u8 g_core_class[64]{}; // 0 = efficiency (or unknown), 1 = performance
bool g_core_hybrid = false;

#ifdef _WIN32
/// Fills g_core_class from the processor topology (highest EfficiencyClass = performance core).
std::string DetectCoreClasses() {
    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &len);
    if (len == 0) {
        return "unknown";
    }
    std::vector<u8> buf(len);
    if (!GetLogicalProcessorInformationEx(
            RelationProcessorCore, reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data()),
            &len)) {
        return "unknown";
    }
    struct Core {
        u8 eff;
        u64 mask;
        u16 group;
    };
    std::vector<Core> cores;
    u8 max_eff = 0;
    for (size_t off = 0; off < len;) {
        const auto* e = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buf.data() + off);
        if (e->Relationship == RelationProcessorCore) {
            cores.push_back({e->Processor.EfficiencyClass,
                             u64(e->Processor.GroupMask[0].Mask), e->Processor.GroupMask[0].Group});
            max_eff = std::max(max_eff, e->Processor.EfficiencyClass);
        }
        off += e->Size;
    }
    std::string p_list, e_list;
    for (const Core& c : cores) {
        if (c.group != 0) {
            continue;
        }
        for (u32 b = 0; b < 64; ++b) {
            if (c.mask >> b & 1) {
                const bool perf = (c.eff == max_eff);
                g_core_class[b] = perf ? 1 : 0;
                (perf ? p_list : e_list) += fmt::format(" {}", b);
            }
        }
        if (c.eff != max_eff) {
            g_core_hybrid = true;
        }
    }
    return fmt::format("performance cores (logical):{} | efficiency cores:{}{}", p_list,
                       e_list.empty() ? " none" : e_list, g_core_hybrid ? "" : " (not hybrid)");
}

/// One line: power source, power mode (overlay scheme) and system timer resolution.
std::string PowerTimerText() {
    std::string out;
    SYSTEM_POWER_STATUS ps{};
    if (GetSystemPowerStatus(&ps)) {
        out += fmt::format("AC {}, battery {}%", ps.ACLineStatus == 1 ? "plugged in" : "NOT plugged in",
                           int(ps.BatteryLifePercent));
    }
    using OverlayFn = DWORD(WINAPI*)(GUID*);
    if (HMODULE pp = LoadLibraryA("powrprof.dll")) {
        if (auto fn = reinterpret_cast<OverlayFn>(GetProcAddress(pp, "PowerGetEffectiveOverlayScheme"))) {
            GUID g{};
            if (fn(&g) == 0) {
                const char* name = "custom";
                const auto eq = [&](u32 d1, u16 d2, u16 d3) {
                    return g.Data1 == d1 && g.Data2 == d2 && g.Data3 == d3;
                };
                if (eq(0xded574b5, 0x45a0, 0x4f42)) {
                    name = "Best performance";
                } else if (eq(0x961cc777, 0x2547, 0x4f9d)) {
                    name = "Best power efficiency";
                } else if (eq(0x3af9b8d9, 0x7c97, 0x431d)) {
                    name = "Better battery";
                } else if (eq(0, 0, 0)) {
                    name = "Balanced / Better performance";
                }
                out += fmt::format(", power mode: {}", name);
            }
        }
    }
    using TimerFn = LONG(NTAPI*)(PULONG, PULONG, PULONG);
    if (HMODULE nt = GetModuleHandleA("ntdll.dll")) {
        if (auto fn = reinterpret_cast<TimerFn>(GetProcAddress(nt, "NtQueryTimerResolution"))) {
            ULONG mn = 0, mx = 0, cur = 0;
            if (fn(&mn, &mx, &cur) == 0) {
                out += fmt::format(", timer resolution {:.2f} ms (best {:.2f} ms)", cur / 10000.0,
                                   mx / 10000.0);
            }
        }
    }
    return out;
}

bool OnAc() {
    SYSTEM_POWER_STATUS ps{};
    return GetSystemPowerStatus(&ps) && ps.ACLineStatus == 1;
}
#else
std::string DetectCoreClasses() { return "n/a"; }
std::string PowerTimerText() { return "n/a"; }
bool OnAc() { return true; }
#endif

/// "gpu thread cores: P 93% E 7%" for the draws sampled since the last call (diag thread only).
std::string CoreShareText() {
    static u64 prev[64]{};
    u64 p = 0, e = 0;
    for (u32 i = 0; i < 64; ++i) {
        const u64 v = g_core_hist[i].load(std::memory_order_relaxed);
        (g_core_class[i] ? p : e) += v - prev[i];
        prev[i] = v;
    }
    const u64 n = p + e;
    if (n == 0) {
        return "gpu thread cores: no samples";
    }
    if (!g_core_hybrid) {
        return fmt::format("gpu thread cores: {} samples (not hybrid)", n);
    }
    return fmt::format("gpu thread cores: P {:.0f}% E {:.0f}% ({} samples)", 100.0 * double(p) / double(n),
                       100.0 * double(e) / double(n), n);
}

std::string MemoryLine(State& s, const ProcMem& pm, u64 pf_delta, double interval) {
    std::string out = fmt::format("memory: working set {} MB, private {} MB, page faults +{} ({:.0f}/s)",
                                  pm.working_set >> 20, pm.private_bytes >> 20, pf_delta,
                                  interval > 0 ? double(pf_delta) / interval : 0.0);
    VramProbe vram;
    GuestMemProbe guest;
    HostCacheProbe host;
    {
        std::scoped_lock lk{s.probe_mutex};
        vram = s.vram_probe;
        guest = s.guest_probe;
        host = s.host_cache_probe;
    }
    if (vram) {
        const auto [used, budget] = vram();
        out += fmt::format(" | vram {} / {} MB", used >> 20, budget >> 20);
    }
    if (guest) {
        const auto [direct, flex_total, flex_free] = guest();
        out += fmt::format(" | guest direct {} / {} MB, flexible {} / {} MB",
                           C::dmem_allocated.load(std::memory_order_relaxed) >> 20, direct >> 20,
                           (flex_total - flex_free) >> 20, flex_total >> 20);
    }
    if (host) {
        const auto [bytes, images] = host();
        out += fmt::format(" | texture cache {} MB in {} images", bytes >> 20, images);
    }
    return out;
}

/// Messages whose count grew since the last summary, most frequent first.
std::string NewWarnings(State& s, size_t max_rows, bool final) {
    std::vector<LogSite*> rows;
    {
        std::scoped_lock lk{s.sites_mutex};
        for (auto& [key, site] : s.sites) {
            if (final ? site.count > 0 : site.count > site.reported) {
                rows.push_back(&site);
            }
        }
        std::sort(rows.begin(), rows.end(), [final](const LogSite* a, const LogSite* b) {
            return final ? a->count > b->count
                         : (a->count - a->reported) > (b->count - b->reported);
        });
        std::string out;
        for (size_t i = 0; i < rows.size() && i < max_rows; ++i) {
            const auto& r = *rows[i];
            const u64 n = final ? r.count : r.count - r.reported;
            const char* lvl = r.level >= 5 ? "CRIT" : r.level == 4 ? "ERR" : r.level == 3 ? "WARN" : "info";
            out += fmt::format("\n    {:>7}x {} [{}] {}:{} {}: {}", n, lvl, r.cls, r.file, r.line,
                               r.func, final && r.last != r.first ? r.first + "  ...  " + r.last : r.last);
        }
        for (auto* r : rows) {
            r->reported = r->count;
        }
        if (out.empty()) {
            return final ? "no warnings" : "no new warnings";
        }
        return fmt::format("{} message sites:{}", rows.size(), out);
    }
}

std::string ResolutionHistogram(State& s, bool delta) {
    std::scoped_lock lk{s.res_mutex};
    std::vector<std::pair<u64, u64>> rows;
    u64 total = 0;
    for (const auto& [size, frames] : s.res_hist) {
        const u64 n = delta ? frames - s.res_hist_reported[size] : frames;
        if (n > 0) {
            rows.emplace_back(size, n);
            total += n;
        }
        if (delta) {
            s.res_hist_reported[size] = frames;
        }
    }
    std::sort(rows.begin(), rows.end(),
              [](const auto& a, const auto& b) { return a.second > b.second; });
    std::string out;
    for (size_t i = 0; i < rows.size() && i < 8; ++i) {
        out += fmt::format("{}{} {:.0f}%", i ? ", " : "", Dim(rows[i].first),
                           total ? 100.0 * double(rows[i].second) / double(total) : 0.0);
    }
    if (rows.size() > 8) {
        out += fmt::format(" (+{} more)", rows.size() - 8);
    }
    return out.empty() ? "none" : out;
}

void FlushFrames(State& s) {
    std::string buf;
    {
        std::scoped_lock lk{s.frame_mutex};
        buf.swap(s.frames_buf);
    }
    if (!buf.empty() && s.frames) {
        std::fwrite(buf.data(), 1, buf.size(), s.frames);
        std::fflush(s.frames);
    }
    // nhlport stage 14a
    std::string pbuf;
    {
        std::scoped_lock lk{s.frame_mutex};
        pbuf.swap(s.passes_buf);
    }
    if (!pbuf.empty() && s.passes) {
        std::fwrite(pbuf.data(), 1, pbuf.size(), s.passes);
        std::fflush(s.passes);
    }
}

void WriteSummary(State& s, double interval) {
    const Counters cur = Snapshot();
    std::string frames_part;
    {
        std::scoped_lock lk{s.frame_mutex};
        const size_t n = s.dts.size() - s.window_begin;
        if (n > 0) {
            std::vector<float> win(s.dts.begin() + s.window_begin, s.dts.end());
            std::sort(win.begin(), win.end());
            double sum = 0;
            u32 slow33 = 0, slow100 = 0;
            for (const float d : win) {
                sum += d;
                slow33 += d > 33.4f;
                slow100 += d > 100.f;
            }
            const float p99 = Pct(win, 99.0);
            frames_part = fmt::format(
                "{} frames, {:.1f} fps (avg {:.1f} ms, median {:.1f}, 99% {:.1f}, max {:.1f}; "
                "1% low {:.1f} fps), >33 ms {}, >100 ms {}, stutters {}",
                n, n / sum * 1000.0, sum / n, Pct(win, 50.0), p99, win.back(),
                1000.0 / std::max(0.001f, p99), slow33, slow100, s.stutters_in_window);
        } else {
            frames_part = "no frames presented";
        }
        s.stutters_in_window = 0;
        s.stutter_events_in_window = 0;
        s.window_begin = s.dts.size();
    }
    const Counters& p = s.prev_summary;
    const auto d = [&](u64 Counters::*m) { return cur.*m - p.*m; };
    const double frames = std::max<double>(1.0, double(d(&Counters::gpu_frame)));
    const double lat_avg = d(&Counters::lat_count)
                               ? double(d(&Counters::lat_ns)) / double(d(&Counters::lat_count)) / 1e6
                               : 0.0;
    std::string line = fmt::format(
        "summary {:.0f} s: {} | gpu frames {} ({:.0f} draws + {:.0f} dispatches, {:.1f} render passes, "
        "{:.1f} gfx + {:.1f} asc submits per frame) | gpu busy {:.0f}% latency {:.1f} ms | "
        "compiles {} pipelines ({:.0f} ms) {} shaders ({:.0f} ms) | gpu waits {} stall {:.0f} ms | "
        "readbacks {} ({} KB, wait {:.0f} ms; cpu-write {} cpu-read {}) | texcache +{} -{} live {} "
        "expand {} depth-recreate {} overlap {} incompatible {} | inval cpu {} cp {} gpu {} uploads {} "
        "({} KB) streamed {} snapshots {} | dropped draws: no-pipeline {} bind-fail {} | compute "
        "fast paths: meta-clear {} image-copy {} image-clear {} hle {} | "
        "files: opens {} reads {} ({} KB) | audio: outputs {} (thread blocked {:.0f} ms) | threads +{} | "
        "flip queue full {} swapchain recreated {} | unmaps {} (to gpu thread {}, wait {:.1f} ms; "
        "no image {}) | scene {}",
        interval, frames_part, d(&Counters::gpu_frame), double(d(&Counters::draws)) / frames,
        double(d(&Counters::dispatches)) / frames, double(d(&Counters::render_passes)) / frames,
        double(d(&Counters::gfx_submits)) / frames, double(d(&Counters::asc_submits)) / frames,
        interval > 0 ? 100.0 * double(d(&Counters::busy_ns)) / (interval * 1e9) : 0.0, lat_avg,
        d(&Counters::pipes), double(d(&Counters::pipe_ns)) / 1e6, d(&Counters::shaders),
        double(d(&Counters::shader_ns)) / 1e6, d(&Counters::gpu_waits),
        double(d(&Counters::stall_ns)) / 1e6, d(&Counters::readbacks), d(&Counters::rb_bytes) >> 10,
        double(d(&Counters::rb_wait_ns)) / 1e6, d(&Counters::rb_cpu_w), d(&Counters::rb_cpu_r),
        d(&Counters::img_new), d(&Counters::img_freed),
        VideoCore::Perf::tc_images.load(std::memory_order_relaxed), d(&Counters::tc_expand),
        d(&Counters::tc_depth), d(&Counters::tc_overlap), d(&Counters::tc_incompat),
        d(&Counters::cpu_inval), d(&Counters::cp_inval), d(&Counters::gpu_inval),
        d(&Counters::refresh), d(&Counters::refresh_bytes) >> 10, d(&Counters::streamed),
        d(&Counters::snapshots), d(&Counters::skip_nopipe), d(&Counters::skip_bind),
        d(&Counters::cs_meta_clear), d(&Counters::cs_image_copy), d(&Counters::cs_image_clear),
        d(&Counters::cs_hle), d(&Counters::file_opens), d(&Counters::file_reads),
        d(&Counters::file_bytes) >> 10,
        d(&Counters::audio_out), double(d(&Counters::audio_wait_ns)) / 1e6,
        d(&Counters::threads_created), d(&Counters::flip_full), d(&Counters::swap_recreates),
        d(&Counters::unmaps), d(&Counters::unmap_sync), double(d(&Counters::unmap_wait_ns)) / 1e6,
        d(&Counters::unmap_skip), ResolutionHistogram(s, true));
    if (VideoCore::Perf::prof_on) {
        // nhlport draw-phase profiler: GPU-thread time per direct draw, by phase.
        namespace P = VideoCore::Perf;
        const u64 n_draw = d(&Counters::prof_draws);
        const u64 n_ind = d(&Counters::prof_ind);
        const u64 n_disp = d(&Counters::prof_disp);
        u64 direct_ns = 0;
        for (u32 i = 0; i < P::ProfIndirect; ++i) {
            direct_ns += cur.prof[i] - p.prof[i];
        }
        const double per = n_draw ? 1.0 / double(n_draw) : 0.0;
        std::string phases;
        for (u32 i = 0; i < P::ProfIndirect; ++i) {
            fmt::format_to(std::back_inserter(phases), " {} {:.2f}", P::ProfPhaseNames[i],
                           double(cur.prof[i] - p.prof[i]) * per / 1e3);
        }
        std::string subs;
        for (u32 i = 0; i < P::ProfSubCount; ++i) {
            fmt::format_to(std::back_inserter(subs), " {} {:.2f}", P::ProfSubNames[i],
                           double(cur.sub[i] - p.sub[i]) * per / 1e3);
        }
        const u64 stream_n = d(&Counters::stream_n);
        const std::string detail = fmt::format(
            " | {} | AC {} | inside (us/draw):{} | stream copies {:.1f}/draw ({:.0f} B avg), arena binds "
            "{:.1f}/draw",
            CoreShareText(), OnAc() ? "on" : "OFF", subs, double(stream_n) * per,
            stream_n ? double(d(&Counters::stream_bytes)) / double(stream_n) : 0.0,
            double(d(&Counters::arena_n)) * per);
        const u64 ind_ns = cur.prof[P::ProfIndirect] - p.prof[P::ProfIndirect];
        const u64 disp_ns = cur.prof[P::ProfDispatch] - p.prof[P::ProfDispatch];
        // nhlport stage 10a: pipeline lookup sub-timers + last-key memo.
        const u64 pp_calls = d(&Counters::pipe_calls);
        const u64 pp_hit = d(&Counters::pipe_hit), pp_miss = d(&Counters::pipe_miss);
        std::string pp_detail;
        if (pp_calls != 0) {
            pp_detail = " | pipeline (us/lookup):";
            for (u32 i = 0; i < P::PipeSubCount; ++i) {
                fmt::format_to(std::back_inserter(pp_detail), " {} {:.2f}", P::PipeSubNames[i],
                               double(cur.pipe[i] - p.pipe[i]) / double(pp_calls) / 1e3);
            }
            fmt::format_to(std::back_inserter(pp_detail), " ({} lookups)", pp_calls);
        }
        if (pp_hit + pp_miss != 0) {
            fmt::format_to(std::back_inserter(pp_detail), " | pipeline memo: {} hit {} miss ({:.0f}%)",
                           pp_hit, pp_miss, 100.0 * double(pp_hit) / double(pp_hit + pp_miss));
        }
        // nhlport draw recorder thread (NHLPORT_DRAW_THREAD=1).
        if (cur.dt_draws != p.dt_draws) {
            fmt::format_to(std::back_inserter(pp_detail),
                           " | draw thread: {} draws, {} drains ({:.1f} ms), {} full, busy {:.1f} ms",
                           cur.dt_draws - p.dt_draws, cur.dt_waits - p.dt_waits,
                           double(cur.dt_wait_ns - p.dt_wait_ns) / 1e6, cur.dt_full - p.dt_full,
                           double(cur.dt_busy_ns - p.dt_busy_ns) / 1e6);
        }
        // nhlport stage 11a: inside the buffers phase (NHLPORT_BUF_PROF=1).
        {
            const auto bi = [&](P::BufIn k) { return cur.bufin[k] - p.bufin[k]; };
            if (n_draw != 0 && bi(P::BiSyncCalls) + bi(P::BiStreamN) != 0) {
                fmt::format_to(std::back_inserter(pp_detail), " | buffers inside (us/draw):");
                for (u32 i = 0; i < P::BiTimeCount; ++i) {
                    fmt::format_to(std::back_inserter(pp_detail), " {} {:.2f}", P::BufInNames[i],
                                   double(bi(P::BufIn(i))) * per / 1e3);
                }
                const u64 sn = bi(P::BiStreamN), rep = bi(P::BiStreamRepeat);
                const u64 sync_n = bi(P::BiSyncCalls), up = bi(P::BiSyncUploads);
                fmt::format_to(
                    std::back_inserter(pp_detail),
                    " | arena: {:.2f} syncs/draw, {} uploaded ({:.0f}%, {:.0f} KB), {} from image, "
                    "{:.2f} written/draw | stream repeats: {} of {} ({:.0f}%, {:.0f} KB, {} same "
                    "frame)",
                    double(sync_n) * per, up, sync_n ? 100.0 * double(up) / double(sync_n) : 0.0,
                    double(bi(P::BiSyncBytes)) / 1024.0, bi(P::BiSyncImage),
                    double(bi(P::BiWritten)) * per, rep, sn,
                    sn ? 100.0 * double(rep) / double(sn) : 0.0,
                    double(bi(P::BiStreamRepeatBytes)) / 1024.0, bi(P::BiStreamSameFrame));
                // stage 11b: texel image sync outcomes + memo
                const u64 si = bi(P::BiSyncImage);
                if (si != 0) {
                    const auto pct = [&](P::BufIn k) { return 100.0 * double(bi(k)) / double(si); };
                    fmt::format_to(
                        std::back_inserter(pp_detail),
                        " | texel sync: {:.2f}/draw, {:.3f} us/call, none {:.0f}% meta {:.0f}% "
                        "filtered {:.0f}% outside {:.0f}% copy {:.0f}%, memo hit {:.0f}% diff {}",
                        double(si) * per, double(bi(P::BiSyncImg)) / double(si) / 1e3,
                        pct(P::BiImgNone), pct(P::BiImgMeta), pct(P::BiImgFiltered),
                        pct(P::BiImgOutside), pct(P::BiImgCopy), pct(P::BiImgMemoHit),
                        bi(P::BiImgMemoDiff));
                }
                // stage 11c: tracker walk / protect / upload split
                const u64 pc = bi(P::BiSyncProtCalls);
                fmt::format_to(std::back_inserter(pp_detail),
                               " | sync split: {} protects ({:.3f}/draw, {:.0f} KB, {:.2f} us each), "
                               "{:.2f} us per upload (copy {:.2f} submit {:.2f})",
                               pc, double(pc) * per, double(bi(P::BiSyncProtBytes)) / 1024.0,
                               pc ? double(bi(P::BiSyncProt)) / double(pc) / 1e3 : 0.0,
                               up ? double(bi(P::BiSyncUpCopy) + bi(P::BiSyncUpSubmit)) /
                                        double(up) / 1e3
                                  : 0.0,
                               up ? double(bi(P::BiSyncUpCopy)) / double(up) / 1e3 : 0.0,
                               up ? double(bi(P::BiSyncUpSubmit)) / double(up) / 1e3 : 0.0);
                // stage 11d-0: re-protect sizing (all arena syncs, per GPU frame)
                static u64 rp_last_frame = 0;
                const u64 rp_frame_now = P::gpu_frame.load(std::memory_order_relaxed);
                const u64 rp_frames = rp_frame_now - rp_last_frame;
                rp_last_frame = rp_frame_now;
                if (rp_frames != 0 && bi(P::BiRpWalks) != 0) {
                    const double pf = 1.0 / double(rp_frames);
                    const u64 dirt = bi(P::BiRpDirtied);
                    fmt::format_to(
                        std::back_inserter(pp_detail),
                        " | reprotect: {} frames, {:.0f} syncs/frame ({:.1f} uploading), {:.1f} "
                        "protects/frame ({:.0f} pages), re-syncs over same-frame protected pages "
                        "{:.1f}/frame ({:.0f} pages, {:.1f} extra upload calls), dirtied {:.0f} "
                        "pages/frame: {:.0f}% protected same frame, {:.0f}% previous frame",
                        rp_frames, double(bi(P::BiRpWalks)) * pf, double(bi(P::BiRpUploads)) * pf,
                        double(bi(P::BiRpProtCalls)) * pf, double(bi(P::BiRpProtPages)) * pf,
                        double(bi(P::BiRpReWalks)) * pf, double(bi(P::BiRpRePages)) * pf,
                        double(bi(P::BiRpExtraUploads)) * pf, double(dirt) * pf,
                        dirt ? 100.0 * double(bi(P::BiRpHot0)) / double(dirt) : 0.0,
                        dirt ? 100.0 * double(bi(P::BiRpHot1)) / double(dirt) : 0.0);
                }
            }
        }
        // nhlport stage 10b: GetProgram memo / find counters (graphics + compute; the ctor/find
        // split is graphics only and needs NHLPORT_PIPE_PROF=1).
        {
            const auto sp = [&](P::SpecCount k) { return cur.spec[k] - p.spec[k]; };
            const u64 m_hit = sp(P::SpecMemoHit), m_miss = sp(P::SpecMemoMiss);
            const u64 finds = sp(P::SpecFinds);
            if (m_hit + m_miss + sp(P::SpecMemoSkip) + finds != 0) {
                fmt::format_to(
                    std::back_inserter(pp_detail),
                    " | spec: memo {} hit {} miss {} skip ({:.0f}%), {} finds avg {:.2f} cmp of "
                    "{:.2f} perms, probe hit {} diff {}, new perms {}",
                    m_hit, m_miss, sp(P::SpecMemoSkip),
                    m_hit + m_miss ? 100.0 * double(m_hit) / double(m_hit + m_miss) : 0.0, finds,
                    finds ? double(sp(P::SpecFindCmp)) / double(finds) : 0.0,
                    finds ? double(sp(P::SpecPerms)) / double(finds) : 0.0, sp(P::SpecFastHit),
                    sp(P::SpecFastDiff), sp(P::SpecNewPerm));
                if (pp_calls != 0) {
                    fmt::format_to(std::back_inserter(pp_detail),
                                   ", us/lookup ctor {:.2f} find {:.2f}",
                                   double(sp(P::SpecCtorNs)) / double(pp_calls) / 1e3,
                                   double(sp(P::SpecFindNs)) / double(pp_calls) / 1e3);
                }
            }
        }
        // nhlport stage 12a: draw census summary + per-shader table (NHLPORT_CENSUS=1)
        if (VideoCore::Census::on) {
            WriteStamped(s, "census", VideoCore::Census::Summary());
            VideoCore::Census::WriteTable(Common::FS::GetUserPath(Common::FS::PathType::LogDir) /
                                          "nhl24_census.txt");
        }
        WriteStamped(
            s, "drawprof",
            fmt::format("{:.0f} s: direct draws {} ({:.0f} ms total, {:.2f} us each; us/draw:{}) | "
                        "indirect {} ({:.0f} ms, {:.2f} us each) | dispatches {} ({:.0f} ms, "
                        "{:.2f} us each)",
                        interval, n_draw, double(direct_ns) / 1e6, double(direct_ns) * per / 1e3,
                        phases, n_ind, double(ind_ns) / 1e6,
                        n_ind ? double(ind_ns) / double(n_ind) / 1e3 : 0.0, n_disp,
                        double(disp_ns) / 1e6,
                        n_disp ? double(disp_ns) / double(n_disp) / 1e3 : 0.0) +
                detail + pp_detail);
    }
    s.prev_summary = cur;
    WriteStamped(s, "summary", line);
}


// ---- nhlport: on-demand guest memory scanner ------------------------------------------------
#ifdef _WIN32
struct ScanPattern {
    std::string label;
    std::string bytes;
};

std::vector<ScanPattern> ParseScanTokens(const std::string& text) {
    std::vector<ScanPattern> out;
    std::istringstream is(text);
    std::string tok;
    auto put_i32 = [](std::string& b, long long v) {
        const s32 i = static_cast<s32>(v);
        b.append(reinterpret_cast<const char*>(&i), 4);
    };
    while (is >> tok) {
        try {
            ScanPattern p;
            p.label = tok;
            if (tok.rfind("f:", 0) == 0) {
                const float f = std::stof(tok.substr(2));
                p.bytes.append(reinterpret_cast<const char*>(&f), 4);
            } else if (tok.rfind("d:", 0) == 0) {
                const double d = std::stod(tok.substr(2));
                p.bytes.append(reinterpret_cast<const char*>(&d), 8);
            } else if (tok.rfind("h:", 0) == 0) {
                for (size_t i = 2; i + 1 < tok.size(); i += 2) {
                    p.bytes.push_back(static_cast<char>(std::stoi(tok.substr(i, 2), nullptr, 16)));
                }
            } else if (tok.rfind("i:", 0) == 0) {
                std::istringstream ls(tok.substr(2));
                std::string part;
                while (std::getline(ls, part, ',')) {
                    put_i32(p.bytes, std::stoll(part));
                }
            } else {
                put_i32(p.bytes, std::stoll(tok));
            }
            if (!p.bytes.empty()) {
                out.push_back(std::move(p));
            }
        } catch (...) {
        }
    }
    return out;
}

bool SafeRead(u64 addr, void* dst, size_t n, size_t* got) {
    SIZE_T g = 0;
    const BOOL ok = ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<LPCVOID>(addr), dst, n, &g);
    *got = g;
    return ok && g == n;
}

struct IntReplace {
    s32 from;
    s32 to;
};

/// Tokens "r:OLD=NEW" (decimal int32). Everything else is ignored.
std::vector<IntReplace> ParseReplacements(const std::string& text) {
    std::vector<IntReplace> out;
    std::istringstream is(text);
    std::string tok;
    while (is >> tok) {
        if (tok.rfind("r:", 0) != 0) {
            continue;
        }
        const auto eq = tok.find('=');
        if (eq == std::string::npos) {
            continue;
        }
        try {
            out.push_back({static_cast<s32>(std::stoll(tok.substr(2, eq - 2))),
                           static_cast<s32>(std::stoll(tok.substr(eq + 1)))});
        } catch (...) {
        }
    }
    return out;
}

std::atomic<bool> g_scan_running{false};

/// Aligned int32 find-and-replace over all mapped guest memory (readable AND writable pages only;
/// WriteProcessMemory fails safely on the rest). Returns the number of values rewritten.
u64 ApplyReplacements(State& s, const std::vector<IntReplace>& reps, bool verbose) {
    ScanRegionsProbe probe;
    {
        std::scoped_lock lk{s.probe_mutex};
        probe = s.scan_probe;
    }
    if (!probe || reps.empty()) {
        return 0;
    }
    constexpr size_t kChunk = 4u << 20;
    std::vector<s32> buf(kChunk / 4);
    u64 changed = 0;
    u64 failed = 0;
    u64 logged = 0;
    for (const auto& r : probe()) {
        for (u64 off = 0; off < r.size; off += kChunk) {
            const size_t n = static_cast<size_t>(std::min<u64>(kChunk, r.size - off));
            size_t got = 0;
            auto scan_words = [&](u64 base_addr, size_t bytes) {
                const size_t words = bytes / 4;
                for (size_t i = 0; i < words; ++i) {
                    const s32 w = buf[i];
                    for (const auto& rep : reps) {
                        if (w != rep.from) {
                            continue;
                        }
                        const u64 addr = base_addr + i * 4;
                        SIZE_T wrote = 0;
                        const s32 to = rep.to;
                        if (WriteProcessMemory(GetCurrentProcess(), reinterpret_cast<LPVOID>(addr),
                                               &to, 4, &wrote) &&
                            wrote == 4) {
                            ++changed;
                            if ((verbose || logged < 5) && logged < 200) {
                                ++logged;
                                Event("patch", fmt::format("{} -> {} @0x{:x} region 0x{:x} \"{}\"",
                                                           rep.from, rep.to, addr, r.base, r.name));
                            }
                        } else {
                            ++failed;
                        }
                    }
                }
            };
            if (SafeRead(r.base + off, buf.data(), n, &got)) {
                scan_words(r.base + off, n);
            } else {
                for (size_t po = 0; po < n; po += 4096) {
                    const size_t pn = std::min<size_t>(4096, n - po);
                    if (SafeRead(r.base + off + po, buf.data(), pn, &got)) {
                        scan_words(r.base + off + po, pn);
                    }
                }
            }
        }
    }
    if (changed || failed) {
        Event("patch", fmt::format("pass done: {} values rewritten, {} not writable", changed, failed));
    }
    return changed;
}

void RunScan(State& s, std::string text) {
    ScanRegionsProbe probe;
    {
        std::scoped_lock lk{s.probe_mutex};
        probe = s.scan_probe;
    }
    if (!probe) {
        Event("scan", "no region probe registered");
        g_scan_running = false;
        return;
    }
    const auto reps = ParseReplacements(text);
    auto pats = ParseScanTokens(text);
    if (pats.empty() && reps.empty()) {
        pats = ParseScanTokens(
            "83500000 61700000 16700000 775000 i:83500000,61700000,0,775000,16700000,950000 "
            "f:83.5 d:83.5");
    }
    constexpr size_t kMaxHitsPerPattern = 60;
    constexpr size_t kChunk = 4u << 20;
    size_t max_pat = 1;
    for (const auto& p : pats) {
        max_pat = std::max(max_pat, p.bytes.size());
    }
    const auto regions = probe();
    std::vector<char> buf(kChunk + 64);
    std::vector<size_t> hit_counts(pats.size(), 0);
    u64 scanned = 0;
    const auto t0 = Clock::now();
    {
        std::string names;
        for (const auto& p : pats) {
            names += p.label + " ";
        }
        Event("scan", fmt::format("start: {} regions, patterns: {}", regions.size(), names));
    }
    auto report = [&](size_t pi, const ScanRegion& r, u64 addr) {
        ++hit_counts[pi];
        if (hit_counts[pi] > kMaxHitsPerPattern) {
            return;
        }
        std::string ctx;
        const u64 from = addr >= 32 ? addr - 32 : addr;
        s32 ints[28]{};
        size_t got = 0;
        // 28 int32 around the hit (aligned to the hit's own alignment)
        SafeRead(from, ints, sizeof(ints), &got);
        for (size_t i = 0; i < got / 4; ++i) {
            ctx += fmt::format("{}{}", i ? "," : "", ints[i]);
        }
        Event("scan", fmt::format("HIT '{}' @0x{:x} (align{}) region 0x{:x}+0x{:x} type={} \"{}\" "
                                  "off=0x{:x} ints@-32: {}",
                                  pats[pi].label, addr, addr % 4, r.base, r.size, r.type, r.name,
                                  addr - r.base, ctx));
    };
    for (const auto& r : regions) {
        scanned += r.size;
        for (u64 off = 0; off < r.size; off += kChunk) {
            const size_t n = static_cast<size_t>(std::min<u64>(kChunk, r.size - off));
            const size_t extra = static_cast<size_t>(std::min<u64>(max_pat - 1, r.size - off - n));
            size_t got = 0;
            std::string_view hay;
            if (SafeRead(r.base + off, buf.data(), n + extra, &got)) {
                hay = std::string_view(buf.data(), n + extra);
                for (size_t pi = 0; pi < pats.size(); ++pi) {
                    size_t pos = 0;
                    while ((pos = hay.find(pats[pi].bytes, pos)) != std::string_view::npos &&
                           pos < n) {
                        report(pi, r, r.base + off + pos);
                        ++pos;
                    }
                }
            } else {
                // Some pages are unreadable (GPU-tracked): scan the readable 4 KB pages only.
                for (size_t po = 0; po < n; po += 4096) {
                    const size_t pn = std::min<size_t>(4096, n - po);
                    if (!SafeRead(r.base + off + po, buf.data(), pn, &got)) {
                        continue;
                    }
                    hay = std::string_view(buf.data(), pn);
                    for (size_t pi = 0; pi < pats.size(); ++pi) {
                        size_t pos = 0;
                        while ((pos = hay.find(pats[pi].bytes, pos)) != std::string_view::npos) {
                            report(pi, r, r.base + off + po + pos);
                            ++pos;
                        }
                    }
                }
            }
        }
    }
    std::string summary;
    for (size_t pi = 0; pi < pats.size(); ++pi) {
        summary += fmt::format("{}={} ", pats[pi].label, hit_counts[pi]);
    }
    Event("scan", fmt::format("done: {:.0f} MB in {:.1f} s; hits: {}",
                              static_cast<double>(scanned) / (1024.0 * 1024.0),
                              std::chrono::duration<double>(Clock::now() - t0).count(), summary));
    if (!reps.empty()) {
        ApplyReplacements(s, reps, true);
    }
    g_scan_running = false;
}

/// Periodic patcher: while <captures>/autopatch exists, its "r:OLD=NEW" tokens are re-applied.
void RunAutoPatch(State& s, std::string text) {
    ApplyReplacements(s, ParseReplacements(text), false);
    g_scan_running = false;
}
#endif // _WIN32
// ---- end nhlport scanner --------------------------------------------------------------------

#ifdef _WIN32
// ---- nhlport: memory access watch (guard pages) ---------------------------------------------
// Records which bytes of chosen guest-memory ranges the game reads/writes (roster decoding project).
// Trigger files in the captures dir (picked up by the sampler thread, deleted when consumed):
//   watch      lines "label 0xADDR LENGTH" -> guard those ranges; every access is recorded
//   watchdump  content = note              -> write captures\watch_<note>.txt (accessed ranges), then clear
//   watchstop                              -> remove all guards
// Each access traps once (PAGE_GUARD), is recorded with its operand width (Zydis), then the page is
// re-armed after a single step. Slow if the game scans the range in a loop; for diagnostics only.
namespace {
constexpr size_t kMaxWatch = 16;
struct WatchRange {
    std::atomic<bool> active{false};
    char label[40]{};
    u64 base = 0;
    u64 len = 0;
    std::vector<u8> rbits;
    std::vector<u8> wbits;
    std::vector<DWORD> prot; // original protection per page (0 = not guarded)
    std::atomic<u64> faults{0};
};
WatchRange g_watch[kMaxWatch];
std::atomic<int> g_watch_n{0};
std::atomic<u64> g_watch_env_lo{~0ull};
std::atomic<u64> g_watch_env_hi{0};
PVOID g_watch_veh = nullptr;
thread_local u64 tl_watch_pending[4];
thread_local int tl_watch_npending = 0;

void WatchMark(WatchRange& r, u64 addr, u64 width, bool write) {
    if (addr < r.base || addr >= r.base + r.len) {
        return;
    }
    if (width == 0) {
        width = 1;
    }
    width = std::min<u64>(width, 65536);
    const u64 end = std::min<u64>(addr + width, r.base + r.len);
    auto& bits = write ? r.wbits : r.rbits;
    for (u64 a = addr; a < end; ++a) {
        const u64 o = a - r.base;
        InterlockedOr8(reinterpret_cast<volatile CHAR*>(&bits[o >> 3]),
                       static_cast<CHAR>(1u << (o & 7)));
    }
}

WatchRange* WatchFind(u64 page, int n) {
    for (int i = 0; i < n; ++i) {
        WatchRange& r = g_watch[i];
        if (r.active.load(std::memory_order_relaxed) && page + 0x1000 > r.base &&
            page < r.base + r.len) {
            return &r;
        }
    }
    return nullptr;
}

LONG CALLBACK WatchVeh(PEXCEPTION_POINTERS ep) {
    const DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code == STATUS_GUARD_PAGE_VIOLATION) {
        const u64 addr = ep->ExceptionRecord->ExceptionInformation[1];
        const u64 page = addr & ~0xFFFull;
        const int n = g_watch_n.load(std::memory_order_acquire);
        WatchRange* hit = WatchFind(page, n);
        if (!hit) {
            if (addr >= g_watch_env_lo.load() && addr < g_watch_env_hi.load()) {
                return EXCEPTION_CONTINUE_EXECUTION; // guard just removed by watchstop
            }
            return EXCEPTION_CONTINUE_SEARCH;
        }
        u64 width = 8;
        const bool write = ep->ExceptionRecord->ExceptionInformation[0] == 1;
        ZydisDecodedInstruction inst;
        ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
        if (ZYAN_SUCCESS(Common::Decoder::Instance()->decodeInstruction(
                inst, ops, reinterpret_cast<void*>(ep->ContextRecord->Rip)))) {
            for (u8 i = 0; i < inst.operand_count_visible; ++i) {
                if (ops[i].type == ZYDIS_OPERAND_TYPE_MEMORY && ops[i].size != 0) {
                    width = ops[i].size / 8;
                    break;
                }
            }
        }
        WatchMark(*hit, addr, width, write);
        hit->faults.fetch_add(1, std::memory_order_relaxed);
        if (tl_watch_npending < 4) {
            tl_watch_pending[tl_watch_npending++] = page;
        }
        ep->ContextRecord->EFlags |= 0x100; // trap flag: re-arm after this instruction
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (code == EXCEPTION_SINGLE_STEP && tl_watch_npending > 0) {
        const int n = g_watch_n.load(std::memory_order_acquire);
        for (int i = 0; i < tl_watch_npending; ++i) {
            const u64 page = tl_watch_pending[i];
            WatchRange* r = WatchFind(page, n);
            if (!r) {
                continue;
            }
            const size_t idx = static_cast<size_t>((page - (r->base & ~0xFFFull)) / 0x1000);
            if (idx < r->prot.size() && r->prot[idx] != 0) {
                DWORD old = 0;
                VirtualProtect(reinterpret_cast<void*>(page), 0x1000, r->prot[idx] | PAGE_GUARD,
                               &old);
            }
        }
        tl_watch_npending = 0;
        ep->ContextRecord->EFlags &= ~0x100u;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

void ApplyWatch(const std::string& text) {
    if (!g_watch_veh) {
        g_watch_veh = AddVectoredExceptionHandler(1, WatchVeh); // before the emulator's own handler
    }
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        std::istringstream ls(line);
        std::string label, a, l;
        if (!(ls >> label >> a >> l)) {
            continue;
        }
        const int idx = g_watch_n.load();
        if (idx >= static_cast<int>(kMaxWatch)) {
            Event("watch", "too many ranges (max 16); use watchstop first");
            break;
        }
        const u64 base = std::stoull(a, nullptr, 0);
        const u64 len = std::stoull(l, nullptr, 0);
        if (len == 0) {
            continue;
        }
        WatchRange& r = g_watch[idx];
        std::snprintf(r.label, sizeof(r.label), "%s", label.c_str());
        r.base = base;
        r.len = len;
        r.rbits.assign(static_cast<size_t>(len / 8 + 1), 0);
        r.wbits.assign(static_cast<size_t>(len / 8 + 1), 0);
        r.faults = 0;
        const u64 p0 = base & ~0xFFFull;
        const u64 p1 = (base + len + 0xFFF) & ~0xFFFull;
        r.prot.assign(static_cast<size_t>((p1 - p0) / 0x1000), 0);
        size_t guarded = 0;
        for (u64 p = p0; p < p1; p += 0x1000) {
            MEMORY_BASIC_INFORMATION mbi{};
            if (VirtualQuery(reinterpret_cast<void*>(p), &mbi, sizeof(mbi)) == sizeof(mbi) &&
                mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS))) {
                r.prot[static_cast<size_t>((p - p0) / 0x1000)] = mbi.Protect;
            }
        }
        u64 lo = g_watch_env_lo.load();
        while (p0 < lo && !g_watch_env_lo.compare_exchange_weak(lo, p0)) {
        }
        u64 hi = g_watch_env_hi.load();
        while (p1 > hi && !g_watch_env_hi.compare_exchange_weak(hi, p1)) {
        }
        r.active.store(true);
        g_watch_n.store(idx + 1, std::memory_order_release);
        for (u64 p = p0; p < p1; p += 0x1000) {
            const DWORD pr = r.prot[static_cast<size_t>((p - p0) / 0x1000)];
            if (pr != 0) {
                DWORD old = 0;
                if (VirtualProtect(reinterpret_cast<void*>(p), 0x1000, pr | PAGE_GUARD, &old)) {
                    ++guarded;
                } else {
                    r.prot[static_cast<size_t>((p - p0) / 0x1000)] = 0;
                }
            }
        }
        Event("watch", fmt::format("'{}' 0x{:x}+0x{:x}: {} of {} pages guarded", r.label, base, len,
                                   guarded, r.prot.size()));
        // Self-test: touch the first byte of the range from this thread; it must trap exactly once.
        {
            const u64 f0 = r.faults.load();
            volatile const u8* probe = reinterpret_cast<volatile const u8*>(base);
            const u8 sink = *probe;
            (void)sink;
            const u64 f1 = r.faults.load();
            Event("watch", fmt::format("selftest '{}': {}", r.label,
                                       f1 > f0 ? "trapped OK" : "NO TRAP (guard not effective)"));
            std::fill(r.rbits.begin(), r.rbits.end(), 0);
            std::fill(r.wbits.begin(), r.wbits.end(), 0);
            r.faults = 0;
        }
    }
}

void DumpWatch(std::string note) {
    for (char& c : note) {
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_' && c != '-') {
            c = '_';
        }
    }
    if (note.empty()) {
        note = "dump";
    }
    const auto path = Common::FS::GetUserPath(Common::FS::PathType::CapturesDir) /
                      ("watch_" + note + ".txt");
    std::ofstream out(path);
    const int n = g_watch_n.load(std::memory_order_acquire);
    for (int i = 0; i < n; ++i) {
        WatchRange& r = g_watch[i];
        if (!r.active.load()) {
            continue;
        }
        u64 total_r = 0;
        u64 total_w = 0;
        for (int pass = 0; pass < 2; ++pass) {
            auto& bits = pass == 0 ? r.rbits : r.wbits;
            u64 run_start = 0;
            bool in_run = false;
            for (u64 o = 0; o <= r.len; ++o) {
                const bool set = o < r.len && (bits[o >> 3] & (1u << (o & 7))) != 0;
                if (set && !in_run) {
                    in_run = true;
                    run_start = o;
                } else if (!set && in_run) {
                    in_run = false;
                    out << r.label << ' ' << (pass == 0 ? 'R' : 'W') << " 0x" << std::hex
                        << run_start << std::dec << ' ' << (o - run_start) << '\n';
                    (pass == 0 ? total_r : total_w) += o - run_start;
                }
            }
        }
        // Are the guards still in place? (something else may re-protect these pages)
        size_t intact = 0;
        size_t lost = 0;
        {
            const u64 p0 = r.base & ~0xFFFull;
            for (size_t k = 0; k < r.prot.size(); ++k) {
                if (r.prot[k] == 0) {
                    continue;
                }
                MEMORY_BASIC_INFORMATION mbi{};
                const u64 p = p0 + k * 0x1000;
                if (VirtualQuery(reinterpret_cast<void*>(p), &mbi, sizeof(mbi)) == sizeof(mbi) &&
                    (mbi.Protect & PAGE_GUARD)) {
                    ++intact;
                } else {
                    ++lost;
                    DWORD old = 0;
                    VirtualProtect(reinterpret_cast<void*>(p), 0x1000, r.prot[k] | PAGE_GUARD, &old);
                }
            }
        }
        Event("watch", fmt::format("guards '{}': {} intact, {} lost (re-armed)", r.label, intact, lost));
        const u64 faults = r.faults.exchange(0);
        std::fill(r.rbits.begin(), r.rbits.end(), 0);
        std::fill(r.wbits.begin(), r.wbits.end(), 0);
        Event("watch", fmt::format("dump '{}' range '{}': {} traps, {} bytes read, {} bytes written",
                                   note, r.label, faults, total_r, total_w));
    }
}

void StopWatch() {
    const int n = g_watch_n.exchange(0);
    for (int i = 0; i < n; ++i) {
        WatchRange& r = g_watch[i];
        r.active.store(false);
        const u64 p0 = r.base & ~0xFFFull;
        for (size_t k = 0; k < r.prot.size(); ++k) {
            if (r.prot[k] != 0) {
                DWORD old = 0;
                VirtualProtect(reinterpret_cast<void*>(p0 + k * 0x1000), 0x1000, r.prot[k], &old);
            }
        }
    }
    Event("watch", "stopped; guards removed");
}

/// Trigger file `dump`: lines "name 0xADDR LENGTH" -> captures\dump_<name>.bin (unreadable pages = zeros).
void DumpMem(const std::string& text) {
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        std::istringstream ls(line);
        std::string name, a, l;
        if (!(ls >> name >> a >> l)) {
            continue;
        }
        const u64 addr = std::stoull(a, nullptr, 0);
        u64 len = std::stoull(l, nullptr, 0);
        len = std::min<u64>(len, 128ull * 1024 * 1024);
        for (char& c : name) {
            if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_' && c != '-') {
                c = '_';
            }
        }
        std::vector<char> buf(static_cast<size_t>(len), 0);
        size_t got = 0;
        u64 bad_pages = 0;
        if (!SafeRead(addr, buf.data(), buf.size(), &got)) {
            for (u64 off = 0; off < len;) {
                const u64 chunk = std::min<u64>(4096 - ((addr + off) & 4095), len - off);
                size_t g = 0;
                if (!SafeRead(addr + off, buf.data() + off, static_cast<size_t>(chunk), &g)) {
                    std::fill_n(buf.data() + off, static_cast<size_t>(chunk), 0);
                    ++bad_pages;
                }
                off += chunk;
            }
        }
        const auto path = Common::FS::GetUserPath(Common::FS::PathType::CapturesDir) /
                          ("dump_" + name + ".bin");
        std::ofstream out(path, std::ios::binary);
        out.write(buf.data(), static_cast<std::streamsize>(buf.size()));
        Event("dump", fmt::format("'{}' 0x{:x}+0x{:x} written, {} unreadable pages zero-filled", name,
                                  addr, len, bad_pages));
    }
}

bool TakeTrigger(const std::filesystem::path& p, std::string& text) {
    std::error_code ec;
    if (!std::filesystem::exists(p, ec)) {
        return false;
    }
    if (std::ifstream in{p}; in) {
        text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    std::filesystem::remove(p, ec);
    return true;
}
} // namespace
// ---- end nhlport watch ----------------------------------------------------------------------
#endif // _WIN32

void SamplerThread() {
    Common::SetCurrentThreadName("nhlport:Diag");
    State& s = S();
    Clock::time_point last_summary = Clock::now();
    u64 prev_pf = ProcessMemory().page_faults;
    Clock::time_point last_mem = Clock::now();
    const std::filesystem::path mark_trigger =
        Common::FS::GetUserPath(Common::FS::PathType::CapturesDir) / "diagmark";
    const std::filesystem::path scan_trigger =
        Common::FS::GetUserPath(Common::FS::PathType::CapturesDir) / "scan";
    const std::filesystem::path autopatch_file =
        Common::FS::GetUserPath(Common::FS::PathType::CapturesDir) / "autopatch";
    Clock::time_point last_autopatch = Clock::now() - std::chrono::hours(1);
    u32 tick = 0;
    while (true) {
        {
            std::unique_lock lk{s.sampler_mutex};
            if (s.sampler_cv.wait_for(lk, std::chrono::seconds(1), [&] { return s.sampler_stop; })) {
                break;
            }
        }
        ++tick;
        FlushFrames(s);
        SampleThreads(s);
        if (s.threads) {
            const double t = Seconds(s);
            std::string rows;
            for (const auto& th : s.thread_samples) {
                if (th.alive && th.pct >= 0.5) {
                    rows += fmt::format("{:.1f},{},\"{}\",{:.1f}\n", t, th.tid, th.name, th.pct);
                }
            }
            if (!rows.empty()) {
                std::fwrite(rows.data(), 1, rows.size(), s.threads);
            }
            if (tick % 5 == 0) {
                std::fflush(s.threads);
            }
        }
#ifdef _WIN32
        // nhlport: memory scan trigger file (see diag_log.h).
        {
            std::error_code ec;
            if (std::filesystem::exists(scan_trigger, ec) && !g_scan_running.exchange(true)) {
                std::string text;
                if (std::ifstream in{scan_trigger}; in) {
                    text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
                }
                std::filesystem::remove(scan_trigger, ec);
                std::thread([&s, text] { RunScan(s, text); }).detach();
            }
        }
        // nhlport: memory access watch triggers (see above).
        {
            const auto cap = Common::FS::GetUserPath(Common::FS::PathType::CapturesDir);
            std::string text;
            if (TakeTrigger(cap / "watch", text)) {
                ApplyWatch(text);
            }
            if (TakeTrigger(cap / "watchdump", text)) {
                DumpWatch(text.substr(0, text.find_first_of("\r\n")));
            }
            if (TakeTrigger(cap / "dump", text)) {
                DumpMem(text);
            }
            if (TakeTrigger(cap / "watchstop", text)) {
                StopWatch();
            }
        }
        // nhlport: persistent value patcher (file present = active, re-applied every 10 s).
        {
            std::error_code ec;
            const auto now_ap = Clock::now();
            if (std::chrono::duration<double>(now_ap - last_autopatch).count() >= 10.0 &&
                std::filesystem::exists(autopatch_file, ec) && !g_scan_running.exchange(true)) {
                last_autopatch = now_ap;
                std::string text;
                if (std::ifstream in{autopatch_file}; in) {
                    text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
                }
                std::thread([&s, text] { RunAutoPatch(s, text); }).detach();
            }
        }
#endif
        // User marker through a file: the content becomes the note.
        {
            std::error_code ec;
            if (std::filesystem::exists(mark_trigger, ec)) {
                std::string note;
                if (std::ifstream in{mark_trigger}; in) {
                    std::getline(in, note);
                }
                std::filesystem::remove(mark_trigger, ec);
                Marker(note.empty() ? "file trigger" : note);
            }
        }
        const auto now = Clock::now();
        const double since = std::chrono::duration<double>(now - last_summary).count();
        if (since >= s.interval_s) {
            last_summary = now;
            WriteSummary(s, since);
            WriteStamped(s, "summary", ThreadTable(s, 12));
            const ProcMem pm = ProcessMemory();
            const double mem_interval = std::chrono::duration<double>(now - last_mem).count();
            WriteStamped(s, "summary", MemoryLine(s, pm, pm.page_faults - prev_pf, mem_interval));
            prev_pf = pm.page_faults;
            last_mem = now;
            WriteStamped(s, "summary", NewWarnings(s, 10, false));
        }
        if (s.log && tick % 2 == 0) {
            std::unique_lock lk{s.log_mutex, std::defer_lock};
            if (lk.try_lock_for(std::chrono::milliseconds(200))) {
                std::fflush(s.log);
            }
        }
    }
    {
        std::scoped_lock lk{s.sampler_mutex};
        s.sampler_exited = true;
    }
    s.sampler_cv.notify_all();
}

/// Observes GPU completions between draws: without it a completion is only noticed when the GPU
/// thread next refreshes the timeline, which inflates the latency / busy estimate while it idles.
void GpuPollThread() {
    Common::SetCurrentThreadName("nhlport:DiagGpu");
    State& s = S();
    while (!s.gpu_poll_stop.load(std::memory_order_relaxed)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        GpuRefreshProbe probe;
        {
            std::scoped_lock lk{s.probe_mutex};
            probe = s.gpu_refresh_probe;
        }
        if (probe) {
            probe();
        }
    }
}

// nhlport stage 14c: (re)writes nhl24_passdraws.csv from the per-draw stats of the watched
// depth-only pass, one row per vertex/pixel shader pair, most draws first. final = also log a
// "pass-draws:" summary line.
void DumpDrawStats(State& s, bool final) {
    if (s.ds_path.empty()) {
        return;
    }
    std::vector<std::pair<std::pair<u64, u64>, State::DrawAgg>> rows;
    std::array<u64, 7> hist{};
    u64 frames = 0;
    {
        std::scoped_lock lk{s.ds_mutex};
        rows.assign(s.ds.begin(), s.ds.end());
        hist = s.ds_hist;
        frames = s.ds_frames;
    }
    if (rows.empty()) {
        return;
    }
    std::sort(rows.begin(), rows.end(),
              [](const auto& a, const auto& b) { return a.second.draws > b.second.draws; });
    std::string out = "vs,ps,draws,frames,draws_per_frame,idx_avg,idx_min,idx_max,indexed,"
                      "indirect,skipped,first_frame,last_frame\n";
    u64 total = 0;
    for (const auto& [key, a] : rows) {
        total += a.draws;
        fmt::format_to(std::back_inserter(out), "{:#x},{:#x},{},{},{:.2f},{},{},{},{},{},{},{},{}\n",
                       key.first, key.second, a.draws, a.frames,
                       a.frames ? double(a.draws) / double(a.frames) : 0.0,
                       a.idx_draws ? a.idx_sum / a.idx_draws : 0,
                       a.idx_draws ? a.idx_min : 0, a.idx_max, a.indexed, a.indirect, a.skipped,
                       a.first_frame, a.last_frame);
    }
    if (std::FILE* f = OpenFile(s.ds_path)) {
        std::fwrite(out.data(), 1, out.size(), f);
        std::fclose(f);
    }
    if (final) {
        WriteStamped(s, "pass-draws",
                     fmt::format("watched pass: {} draws in {} GPU frames, {} shader pairs; index "
                                 "counts <=6 {}, <=36 {}, <=300 {}, <=3000 {}, <=30000 {}, more "
                                 "{}, indirect {}",
                                 total, frames, rows.size(), hist[0], hist[1], hist[2], hist[3],
                                 hist[4], hist[5], hist[6]));
    }
}

void WriteFinalSummary(State& s, const char* reason) {
    const double session_s = Seconds(s);
    WriteLine(s, "");
    WriteStamped(s, "final", fmt::format("session ended ({}), {:.1f} s", reason, session_s));
    {
        std::scoped_lock lk{s.frame_mutex};
        std::vector<float> all = s.dts;
        if (!all.empty()) {
            std::sort(all.begin(), all.end());
            double sum = 0;
            u32 slow33 = 0, slow50 = 0, slow100 = 0;
            for (const float d : all) {
                sum += d;
                slow33 += d > 33.4f;
                slow50 += d > 50.f;
                slow100 += d > 100.f;
            }
            const float p99 = Pct(all, 99.0), p999 = Pct(all, 99.9);
            WriteStamped(
                s, "final",
                fmt::format("frames {}: {:.1f} fps average (avg {:.2f} ms), median {:.2f} ms, 90% {:.2f}, "
                            "99% {:.2f}, 99.9% {:.2f}, max {:.1f} ms; 1% low {:.1f} fps, 0.1% low {:.1f} "
                            "fps; >33 ms {} ({:.1f}%), >50 ms {}, >100 ms {}",
                            all.size(), all.size() / sum * 1000.0, sum / all.size(), Pct(all, 50.0),
                            Pct(all, 90.0), p99, p999, all.back(), 1000.0 / std::max(0.001f, p99),
                            1000.0 / std::max(0.001f, p999), slow33,
                            100.0 * slow33 / all.size(), slow50, slow100));
            constexpr float edges[] = {8.4f, 12.6f, 16.8f, 20.f, 25.f, 33.4f, 50.f, 100.f, 250.f};
            std::string hist = "frame time histogram:";
            size_t pos = 0;
            float lo = 0.f;
            for (const float hi : edges) {
                size_t n = 0;
                while (pos < all.size() && all[pos] <= hi) {
                    ++pos;
                    ++n;
                }
                hist += fmt::format(" {:.0f}-{:.0f}ms {:.1f}%", lo, hi, 100.0 * n / all.size());
                lo = hi;
            }
            hist += fmt::format(" >250ms {:.1f}%", 100.0 * (all.size() - pos) / all.size());
            WriteStamped(s, "final", hist);
        }
        if (!s.worst.empty()) {
            std::vector<FrameRec> worst = s.worst;
            std::sort(worst.begin(), worst.end(),
                      [](const FrameRec& a, const FrameRec& b) { return a.dt_ms > b.dt_ms; });
            std::string out = "longest frames (frame @t: dt | compiles | gpu stall | readbacks | "
                              "images | invalidations | file | gpu busy / gpu thread / jobs | flags):";
            for (const auto& w : worst) {
                out += fmt::format(
                    "\n    #{} @{:.1f}s: {:.1f} ms | {} ({:.1f} ms) | {:.1f} ms | {} ({:.1f} ms) | +{} | "
                    "{} | {} KB | {:.1f} / {:.1f} / {:.1f} ms | {} {}",
                    w.frame, w.t_s, w.dt_ms, w.pipes, w.pipe_ms, w.stall_ms, w.readbacks,
                    w.rb_wait_ms, w.img_new, w.inval, w.file_kb, w.gpu_busy_ms, w.gpu_thr_ms,
                    w.jobs_ms, w.flags, Dim((u64(w.scene_w) << 32) | w.scene_h));
            }
            WriteStamped(s, "final", out);
        }
        if (!s.markers.empty()) {
            std::string out = fmt::format("{} user markers:", s.markers.size());
            for (const auto& m : s.markers) {
                out += fmt::format("\n    @{:.1f}s frame #{} (gpu frame {}): {}", m.t_s, m.frame,
                                   m.gpu_frame, m.note);
            }
            WriteStamped(s, "final", out);
        }
    }
    const Counters c = Snapshot();
    WriteStamped(
        s, "final",
        fmt::format("totals: gpu frames {} | compiles {} pipelines ({:.0f} ms) {} shaders ({:.0f} ms) | "
                    "gpu waits {} stall {:.0f} ms | readbacks {} ({} MB, wait {:.0f} ms; cpu-write {} "
                    "cpu-read {}) | texcache images +{} -{} live {} expand {} depth-recreate {} "
                    "overlap {} incompatible {} | inval cpu {} cp {} gpu {} uploads {} ({} MB) "
                    "streamed {} snapshots {} | dropped draws no-pipeline {} bind-fail {} | compute "
                    "fast paths: meta-clear {} image-copy {} image-clear {} hle {} | files: "
                    "opens {} reads {} ({} MB) | audio outputs {} (thread blocked {:.0f} ms) | guest threads {} | "
                    "flip queue full {} swapchain recreated {} | gpu busy {:.0f}% of session, "
                    "avg submit latency {:.1f} ms",
                    c.gpu_frame, c.pipes, double(c.pipe_ns) / 1e6, c.shaders,
                    double(c.shader_ns) / 1e6, c.gpu_waits, double(c.stall_ns) / 1e6, c.readbacks,
                    c.rb_bytes >> 20, double(c.rb_wait_ns) / 1e6, c.rb_cpu_w, c.rb_cpu_r, c.img_new,
                    c.img_freed, VideoCore::Perf::tc_images.load(std::memory_order_relaxed),
                    c.tc_expand, c.tc_depth, c.tc_overlap, c.tc_incompat, c.cpu_inval, c.cp_inval,
                    c.gpu_inval, c.refresh, c.refresh_bytes >> 20, c.streamed, c.snapshots,
                    c.skip_nopipe, c.skip_bind, c.cs_meta_clear, c.cs_image_copy,
                    c.cs_image_clear, c.cs_hle, c.file_opens, c.file_reads, c.file_bytes >> 20,
                    c.audio_out, double(c.audio_wait_ns) / 1e6, c.threads_created, c.flip_full,
                    c.swap_recreates, session_s > 0 ? 100.0 * double(c.busy_ns) / (session_s * 1e9) : 0.0,
                    c.lat_count ? double(c.lat_ns) / double(c.lat_count) / 1e6 : 0.0));
    {
        namespace P = VideoCore::Perf;
        const char* names[] = {"pool-alias", "depth-recreate", "expand", "left-target", "left-copy",
                               "right-chance", "resolve-failed", "gc", "unmap", "tile-mode"};
        std::string out = "texture cache frees by reason:";
        for (u32 i = 0; i < P::FreeReasonCount; ++i) {
            out += fmt::format(" {} {}", names[i], P::tc_free[i].load(std::memory_order_relaxed));
        }
        WriteStamped(s, "final", out);
    }
    {
        std::scoped_lock lk{s.shortcut_mutex};
        if (!s.shortcuts.empty()) {
            std::vector<const ShortcutRec*> recs;
            for (const auto& [key, rec] : s.shortcuts) {
                recs.push_back(&rec);
            }
            std::sort(recs.begin(), recs.end(), [](const ShortcutRec* a, const ShortcutRec* b) {
                return a->count > b->count;
            });
            std::string out = fmt::format(
                "compute dispatches replaced by emulator fast paths ({} shader/target pairs; "
                "these are intentional, not bind failures):",
                recs.size());
            for (const ShortcutRec* rec : recs) {
                out += fmt::format("\n    {:>8}x {} cs {:#x}: {}", rec->count, rec->kind,
                                   rec->hash, rec->details);
            }
            WriteStamped(s, "final", out);
        }
    }
    WriteStamped(s, "final", fmt::format("scene resolutions (share of gpu frames): {}",
                                         ResolutionHistogram(s, false)));
    {
        // Session-wide CPU per thread from the cumulative thread times.
        std::vector<std::pair<std::string, double>> rows;
        double total = 0;
        for (const auto& t : s.thread_samples) {
            const double pct = session_s > 0 ? double(t.cpu_100ns) / (session_s * 1e7) * 100.0 : 0.0;
            total += pct;
            if (pct >= 1.0) {
                rows.emplace_back(t.name, pct);
            }
        }
        std::sort(rows.begin(), rows.end(),
                  [](const auto& a, const auto& b) { return a.second > b.second; });
        std::string out = fmt::format("cpu per thread over the session (total {:.0f}%):", total);
        for (size_t i = 0; i < rows.size() && i < 20; ++i) {
            out += fmt::format(" {} {:.0f}%", rows[i].first, rows[i].second);
        }
        WriteStamped(s, "final", out);
    }
    const ProcMem pm = ProcessMemory();
    WriteStamped(s, "final", MemoryLine(s, pm, pm.page_faults, session_s));
    WriteStamped(s, "final", NewWarnings(s, 40, true));
}

} // namespace

bool Enabled() {
    return S().enabled.load(std::memory_order_relaxed);
}

void SampleGpuCore() {
#ifdef _WIN32
    static std::atomic<bool> first{true};
    if (first.exchange(false)) {
        const std::string topo = DetectCoreClasses();
        GROUP_AFFINITY ga{};
        GetThreadGroupAffinity(GetCurrentThread(), &ga);
        SetSessionInfo("gpu thread", fmt::format("priority {}, affinity mask 0x{:x}, {}",
                                                 GetThreadPriority(GetCurrentThread()),
                                                 u64(ga.Mask), topo));
    }
    const DWORD n = GetCurrentProcessorNumber();
    if (n < 64) {
        auto& c = g_core_hist[n];
        c.store(c.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    }
#endif
}

void SetSessionInfo(std::string key, std::string value) {
    State& s = S();
    if (s.initialized.load(std::memory_order_acquire)) {
        WriteStamped(s, "info", fmt::format("{}: {}", key, value));
        return;
    }
    std::scoped_lock lk{s.info_mutex};
    s.pending_info.emplace_back(std::move(key), std::move(value));
}

void Init() {
    State& s = S();
    if (s.initialized.load(std::memory_order_acquire)) {
        return;
    }
    const auto env_on = [](const char* name, bool def) {
        const char* v = std::getenv(name);
        if (!v || !*v) {
            return def;
        }
        return !(v[0] == '0' || v[0] == 'n' || v[0] == 'N' || v[0] == 'f' || v[0] == 'F');
    };
    // Release builds run without the diagnostic log and the capture triggers; NHLPORT_DIAG=1
    // turns them on (nhl24_diag.log, frames CSV, captures/* triggers, F1 marker).
    if (!env_on("NHLPORT_DIAG", false)) {
        LOG_INFO(Config, "nhlport diagnostics off (set NHLPORT_DIAG=1 to enable)");
        return;
    }
    s.frames_csv = env_on("NHLPORT_DIAG_FRAMES", true);
    if (const char* v = std::getenv("NHLPORT_DIAG_INTERVAL"); v && *v) {
        s.interval_s = std::clamp(std::atof(v), 1.0, 600.0);
    }
    const auto dir = Common::FS::GetUserPath(Common::FS::PathType::LogDir);
    s.log = OpenFile(dir / "nhl24_diag.log");
    if (!s.log) {
        LOG_ERROR(Config, "nhlport diag log: cannot open {}", (dir / "nhl24_diag.log").string());
        return;
    }
    if (s.frames_csv) {
        s.frames = OpenFile(dir / "nhl24_frames.csv");
        if (s.frames) {
            std::fputs(FramesHeader, s.frames);
            std::fputc('\n', s.frames);
        }
    }
    if (const char* v = std::getenv("NHLPORT_PASS_STATS"); v && *v && *v != '0') {
        s.passes = OpenFile(dir / "nhl24_passes.csv"); // nhlport stage 14a
        if (s.passes) {
            std::fputs("gpu_frame,draws,skipped,kept_clear,other_draws,kinds,warm,cskipped,"
                       "unattr_us,kind_us\n",
                       s.passes);
        }
    }
    if (const char* v = std::getenv("NHLPORT_PASS_DRAWSTATS"); v && *v && *v != '0') {
        s.ds_path = dir / "nhl24_passdraws.csv"; // nhlport stage 14c (written by DumpDrawStats)
    }
    s.threads = OpenFile(dir / "nhl24_threads.csv");
    if (s.threads) {
        std::fputs("t_s,tid,name,cpu_pct\n", s.threads);
    }
    s.t0 = Clock::now();
    s.worst.reserve(WorstFrames + 1);
    s.dts.reserve(1 << 16);
    s.prev_proc_100ns = ProcessCpu100ns();
    s.prev_page_faults = ProcessMemory().page_faults;

    WriteLine(s, "# NHL24 PC diagnostic log");
    WriteLine(s, fmt::format("# started {} (t = 0.000 s); summaries every {:.0f} s; per-frame rows in "
                             "nhl24_frames.csv ({}); thread CPU in nhl24_threads.csv",
                             TimeString(), s.interval_s, s.frames_csv ? "on" : "off"));
    WriteLine(s, fmt::format("# host: {}", SystemSummary()));
    {
        std::scoped_lock lk{s.info_mutex};
        for (const auto& [k, v] : s.pending_info) {
            WriteLine(s, fmt::format("# {}: {}", k, v));
        }
        s.pending_info.clear();
    }
    static const char* const env_names[] = {
        "NHLPORT_GPU_CLOCK",   "NHLPORT_READBACK_DRAIN", "NHLPORT_STREAMED",
        "NHLPORT_MIP_MEMO",    "NHLPORT_GPU_INVAL_SMALL", "NHLPORT_META_ERASE",
        "NHLPORT_WRITEDATA_FAULT", "NHLPORT_VTX_KILL",   "NHLPORT_DIAG_FRAMES",
        "NHLPORT_DIAG_INTERVAL",
        "NHLPORT_DRAW_PROF", "NHLPORT_DRAW_PROF_SUB", "NHLPORT_GPU_PIN", "NHLPORT_VBLANK",
        "NHLPORT_FIRST_SHELF", "NHLPORT_DESC_MEMO",
    };
    std::string env_line;
    for (const char* name : env_names) {
        if (const char* v = std::getenv(name); v && *v) {
            env_line += fmt::format(" {}={}", name, v);
        }
    }
    WriteLine(s, fmt::format("# power / timer: {}", PowerTimerText()));
    WriteLine(s, fmt::format("# environment overrides:{}", env_line.empty() ? " none" : env_line));
    WriteLine(s, "# frame flags: S stutter (dt > 2.5x median or > 100 ms), C pipeline/shader compile, "
                 "W gpu stall > 2 ms, R scene resolution changed, X >= 20 images created, "
                 "I >= 50 invalidations, F >= 512 KB file reads, G gpu busy >= 90% of frame, "
                 "T gpu thread CPU >= 90% of frame (work or spinning), D draws dropped, P >= 200 page faults, "
                 "A no audio output for > 100 ms, Q flip backlog >= 3, M user marker");
    WriteLine(s, "");
    if (s.log) {
        std::fflush(s.log);
    }
    if (s.frames) {
        std::fflush(s.frames);
    }
    if (s.threads) {
        std::fflush(s.threads);
    }
    s.initialized.store(true, std::memory_order_release);
    s.enabled.store(true, std::memory_order_release);
    s.sampler = std::thread(SamplerThread);
    s.gpu_poll = std::thread(GpuPollThread);
    LOG_INFO(Config, "nhlport diag log: {}", (dir / "nhl24_diag.log").string());
}

void Flush() {
    State& s = S();
    if (!s.initialized.load(std::memory_order_acquire)) {
        return;
    }
    FlushFrames(s);
    std::unique_lock lk{s.log_mutex, std::defer_lock};
    if (lk.try_lock_for(std::chrono::seconds(1))) {
        if (s.log) {
            std::fflush(s.log);
        }
    }
    if (s.threads) {
        std::fflush(s.threads);
    }
}

void Shutdown(const char* reason) {
    State& s = S();
    if (!s.initialized.load(std::memory_order_acquire) || s.shutdown_done.exchange(true)) {
        return;
    }
    s.enabled.store(false, std::memory_order_release);
    s.gpu_poll_stop.store(true, std::memory_order_relaxed);
    if (s.gpu_poll.joinable()) {
        s.gpu_poll.join();
    }
    {
        std::unique_lock lk{s.sampler_mutex};
        s.sampler_stop = true;
        s.sampler_cv.notify_all();
        // Wait briefly for the sampler; on a crash path it may be stuck, so do not block forever.
        s.sampler_cv.wait_for(lk, std::chrono::seconds(3), [&] { return s.sampler_exited; });
    }
    if (s.sampler.joinable()) {
        if (s.sampler_exited) {
            s.sampler.join();
        } else {
            s.sampler.detach();
        }
    }
    FlushFrames(s);
    if (const u64 sk = s.skip_total.load(std::memory_order_relaxed),
        kept = s.skip_kept_total.load(std::memory_order_relaxed);
        sk || kept) { // nhlport stage 14b
        WriteStamped(s, "pass-skip",
                     fmt::format("{} draws skipped by NHLPORT_SKIP_PASS, {} kept (depth clear)", sk,
                                 kept));
    }
    if (const u64 w = s.warm_total.load(std::memory_order_relaxed)) { // nhlport stage 14c
        WriteStamped(s, "pass-warm",
                     fmt::format("{} skip-listed draws drawn normally during warm-up", w));
    }
    if (const u64 sk = s.cskip_total.load(std::memory_order_relaxed),
        kept = s.ckept_total.load(std::memory_order_relaxed);
        sk || kept) { // nhlport stage 14c
        WriteStamped(s, "pass-cskip",
                     fmt::format("{} draws skipped by NHLPORT_SKIP_CPASS, {} kept (clear)", sk,
                                 kept));
    }
    DumpDrawStats(s, true); // nhlport stage 14c
    WriteFinalSummary(s, reason);
    std::unique_lock lk{s.log_mutex, std::defer_lock};
    const bool locked = lk.try_lock_for(std::chrono::seconds(2));
    if (s.log) {
        std::fflush(s.log);
        if (locked) {
            std::fclose(s.log);
            s.log = nullptr;
        }
    }
    if (s.frames) {
        std::fclose(s.frames);
        s.frames = nullptr;
    }
    if (s.threads) {
        std::fclose(s.threads);
        s.threads = nullptr;
    }
    if (s.passes) {
        std::fclose(s.passes);
        s.passes = nullptr;
    }
}

void Event(const char* category, std::string message) {
    State& s = S();
    if (!s.enabled.load(std::memory_order_relaxed)) {
        return;
    }
    WriteStamped(s, category, message);
}

void Marker(std::string note) {
    State& s = S();
    if (!s.enabled.load(std::memory_order_relaxed)) {
        return;
    }
    u64 frame = 0;
    {
        std::scoped_lock lk{s.frame_mutex};
        frame = s.frame_no;
        s.markers.push_back(MarkerRec{Seconds(s), frame,
                                   VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed), note});
        ++s.marker_count;
    }
    s.marker_flag.store(1, std::memory_order_relaxed);
    s.marker_shots.fetch_add(1, std::memory_order_relaxed);
    WriteStamped(s, "marker",
                 fmt::format("#{} at frame {} (gpu frame {}): {}", s.marker_count, frame,
                             VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed), note));
}

static const std::vector<u64>& CaptureDispatchHashes() {
    static const std::vector<u64> hashes = [] {
        std::vector<u64> v;
        if (const char* e = std::getenv("NHLPORT_DIAG_F1_CS"); e && *e) {
            std::string list{e};
            size_t pos = 0;
            while (pos <= list.size()) {
                const size_t comma = list.find(',', pos);
                const std::string item = list.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
                if (!item.empty()) {
                    v.push_back(std::strtoull(item.c_str(), nullptr, 16));
                }
                if (comma == std::string::npos) {
                    break;
                }
                pos = comma + 1;
            }
        } else {
            v = {0x2c569595ull, 0x5bb1bf02ull};
        }
        return v;
    }();
    return hashes;
}

bool CaptureMatchesDispatch(u64 pgm_hash) {
    if (VideoCore::Perf::dump_cs_pending.load(std::memory_order_relaxed) == 0) {
        return false;
    }
    const auto& hashes = CaptureDispatchHashes();
    return std::find(hashes.begin(), hashes.end(), pgm_hash) != hashes.end();
}

namespace {
std::atomic<u32> pass_dump_requests{0}; // nhlport stage 15
} // namespace

void RequestPassDump() {
    pass_dump_requests.fetch_add(1, std::memory_order_relaxed);
}

bool ConsumePassDumpRequest() {
    return pass_dump_requests.exchange(0, std::memory_order_relaxed) != 0;
}

void ArmCapture(std::string note) {
    RequestPassDump(); // nhlport stage 15: F1 also asks the pass inspector for a frame dump
    State& s = S();
    if (!s.enabled.load(std::memory_order_relaxed)) {
        return;
    }
    Marker(std::move(note));
    VideoCore::Perf::trace_request.store(3, std::memory_order_relaxed);
    if (!CaptureDispatchHashes().empty()) {
        VideoCore::Perf::dump_cs_pending.store(1, std::memory_order_relaxed);
    }
    std::string list;
    for (const u64 h : CaptureDispatchHashes()) {
        list += fmt::format("{}{:#x}", list.empty() ? "" : ",", h);
    }
    WriteStamped(s, "capture",
                 fmt::format("draw log 3 frames + images of cs [{}] (gpu frame {})", list,
                             VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed)));
}

bool ConsumeMarkerScreenshot() {
    State& s = S();
    u32 n = s.marker_shots.load(std::memory_order_relaxed);
    while (n > 0) {
        if (s.marker_shots.compare_exchange_weak(n, n - 1, std::memory_order_relaxed)) {
            return true;
        }
    }
    return false;
}

void OnGpuFrameBoundary() {
    State& s = S();
    if (!s.enabled.load(std::memory_order_relaxed)) {
        return;
    }
    const u64 scene = s.largest_depth ? s.largest_depth : s.largest_any;
    s.scene_packed.store(scene, std::memory_order_relaxed);
    s.rt_sizes.store(s.rp_count, std::memory_order_relaxed);
    s.rp_last_frame.store(s.rp_in_frame, std::memory_order_relaxed);
    if (scene != 0) {
        std::scoped_lock lk{s.res_mutex};
        ++s.res_hist[scene];
    }
    s.rp_count = 0;
    s.rp_in_frame = 0;
    s.largest_depth = 0;
    s.largest_any = 0;

    // nhlport stage 14a: one nhl24_passes.csv row per GPU frame, kinds sorted by draws.
    if (s.passes && (s.pass_kind_count || s.pass_skipped || s.pass_kept_clear || s.pass_warm ||
                     s.pass_cskipped || s.pass_unattr_ns)) {
        auto* kinds = s.pass_kinds.data();
        const u32 n = s.pass_kind_count;
        std::sort(kinds, kinds + n,
                  [](const State::PassKind& a, const State::PassKind& b) { return a.draws > b.draws; });
        u64 total = s.pass_overflow;
        std::string list;
        std::string kind_us; // stage 14c: same order as kinds, empty unless NHLPORT_PASS_TIMERS
        bool any_ns = s.pass_unattr_ns != 0;
        for (u32 i = 0; i < n; ++i) {
            any_ns |= kinds[i].ns != 0;
        }
        for (u32 i = 0; i < n; ++i) {
            const auto& k = kinds[i];
            total += k.draws;
            const u32 w = u32(k.key >> 40) & 0xffffu, h = u32(k.key >> 24) & 0xffffu;
            const bool depth = ((k.key >> 8) & 1u) != 0;
            const u32 nc = u32(k.key & 0xffu);
            fmt::format_to(std::back_inserter(list), "{}{}x{}{}c{}={}", i ? " " : "", w, h,
                           depth ? "D" : "-", nc, k.draws);
            if (any_ns) {
                fmt::format_to(std::back_inserter(kind_us), "{}{}x{}{}c{}={}", i ? " " : "", w, h,
                               depth ? "D" : "-", nc, (k.ns + 500) / 1000);
            }
            if (k.regs_depth_only) {
                fmt::format_to(std::back_inserter(list), "r{}", k.regs_depth_only);
                const u32 rw = u32(k.reg >> 32), rh = u32(k.reg & 0xffffffffu);
                if (rw != w || rh != h) {
                    fmt::format_to(std::back_inserter(list), "@{}x{}", rw, rh);
                }
            }
        }
        std::string row = fmt::format(
            "{},{},{},{},{},{},{},{},{},{}\n",
            VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed), total, s.pass_skipped,
            s.pass_kept_clear, s.pass_overflow, list, s.pass_warm, s.pass_cskipped,
            any_ns ? fmt::format("{}", (s.pass_unattr_ns + 500) / 1000) : std::string{}, kind_us);
        {
            std::scoped_lock lk{s.frame_mutex};
            s.passes_buf += row;
        }
    }
    s.pass_kind_count = 0;
    s.pass_overflow = 0;
    s.pass_skipped = 0;
    s.pass_kept_clear = 0;
    s.pass_cur = ~0u;
    s.pass_unattr_ns = 0;
    s.pass_warm = 0;
    s.pass_cskipped = 0;
    // nhlport stage 14c: rewrite nhl24_passdraws.csv every 1800 GPU frames (crash-safe-ish).
    if (!s.ds_path.empty()) {
        const u64 frame = VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed);
        if (frame - s.ds_last_dump >= 1800) {
            s.ds_last_dump = frame;
            DumpDrawStats(s, false);
        }
    }
}

void NoteRenderPass(u32 width, u32 height, bool has_depth) {
    State& s = S();
    C::render_passes.fetch_add(1, std::memory_order_relaxed);
    if (!s.enabled.load(std::memory_order_relaxed)) {
        return;
    }
    ++s.rp_in_frame;
    const u64 packed = (u64(width) << 32) | height;
    const u64 area = u64(width) * height;
    if (has_depth && area > (u64(s.largest_depth >> 32) * u32(s.largest_depth))) {
        s.largest_depth = packed;
    }
    if (area > (u64(s.largest_any >> 32) * u32(s.largest_any))) {
        s.largest_any = packed;
    }
    for (u32 i = 0; i < s.rp_count; ++i) {
        if (s.rp_sizes[i] == packed) {
            return;
        }
    }
    if (s.rp_count < s.rp_sizes.size()) {
        s.rp_sizes[s.rp_count++] = packed;
    }
}

void NotePassDraw(u32 width, u32 height, bool has_depth, u32 num_color, bool regs_depth_only,
                  u32 reg_w, u32 reg_h) {
    State& s = S();
    s.pass_cur = ~0u;
    if (!s.passes || !s.enabled.load(std::memory_order_relaxed)) {
        return;
    }
    const u64 key = (u64(std::min<u32>(width, 0xffffu)) << 40) |
                    (u64(std::min<u32>(height, 0xffffu)) << 24) | (u64(has_depth) << 8) |
                    u64(std::min<u32>(num_color, 0xffu));
    State::PassKind* kind = nullptr;
    for (u32 i = 0; i < s.pass_kind_count; ++i) {
        if (s.pass_kinds[i].key == key) {
            kind = &s.pass_kinds[i];
            break;
        }
    }
    if (!kind) {
        if (s.pass_kind_count == s.pass_kinds.size()) {
            ++s.pass_overflow;
            return;
        }
        kind = &s.pass_kinds[s.pass_kind_count++];
        *kind = {key, 0, 0, 0, 0};
    }
    s.pass_cur = u32(kind - s.pass_kinds.data());
    ++kind->draws;
    if (regs_depth_only) {
        if (kind->regs_depth_only++ == 0) {
            kind->reg = (u64(reg_w) << 32) | reg_h;
        }
    }
    const u64 seen_key = key | (u64(regs_depth_only) << 9);
    if (std::find(s.pass_seen.begin(), s.pass_seen.end(), seen_key) == s.pass_seen.end() &&
        s.pass_seen.size() < 256) {
        s.pass_seen.push_back(seen_key);
        WriteStamped(s, "pass-kind",
                     fmt::format("new pass kind {}x{} depth={} colour targets={} (gpu frame {}): "
                                 "register check {}",
                                 width, height, has_depth ? "yes" : "no", num_color,
                                 VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed),
                                 regs_depth_only
                                     ? fmt::format("says depth-only, depth regs {}x{} "
                                                   "(NHLPORT_SKIP_PASS={}x{} would match)",
                                                   reg_w, reg_h, reg_w, reg_h)
                                     : std::string{"says colour is written (never skipped)"}));
    }
}

void NotePassSkip(u32 reg_w, u32 reg_h, bool skipped) {
    State& s = S();
    if (skipped) {
        s.skip_total.fetch_add(1, std::memory_order_relaxed);
    } else {
        s.skip_kept_total.fetch_add(1, std::memory_order_relaxed);
    }
    if (!s.enabled.load(std::memory_order_relaxed)) {
        return;
    }
    if (skipped) {
        ++s.pass_skipped;
    } else {
        ++s.pass_kept_clear;
    }
    static bool logged = false; // GPU thread only
    if (!logged) {
        logged = true;
        WriteStamped(s, "pass-skip",
                     fmt::format("first draw skipped/kept by NHLPORT_SKIP_PASS: depth {}x{} "
                                 "(gpu frame {})",
                                 reg_w, reg_h,
                                 VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed)));
    }
}

void NotePassWarm(bool colour) {
    (void)colour;
    State& s = S();
    s.warm_total.fetch_add(1, std::memory_order_relaxed);
    if (s.enabled.load(std::memory_order_relaxed)) {
        ++s.pass_warm;
    }
}

void NoteWarmTarget(u64 address, u32 extent_w, u32 extent_h, u32 reg_w, u32 reg_h, bool colour,
                    bool done) {
    State& s = S();
    if (!s.enabled.load(std::memory_order_relaxed) || s.warm_log_lines >= 256) {
        return;
    }
    ++s.warm_log_lines;
    WriteStamped(s, "pass-warm",
                 fmt::format("{} {} target {:#x} image {}x{} (regs {}x{}) at gpu frame {}",
                             done ? "warm-up done, skipping from now on:" : "new",
                             colour ? "colour" : "depth", address, extent_w, extent_h, reg_w,
                             reg_h, VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed)));
}

void NoteColourSkip(u32 w, u32 h, bool skipped) {
    State& s = S();
    (skipped ? s.cskip_total : s.ckept_total).fetch_add(1, std::memory_order_relaxed);
    if (!s.enabled.load(std::memory_order_relaxed)) {
        return;
    }
    if (skipped) {
        ++s.pass_cskipped;
    }
    static bool logged_skip = false, logged_kept = false; // GPU thread only
    bool& logged = skipped ? logged_skip : logged_kept;
    if (!logged) {
        logged = true;
        WriteStamped(s, "pass-cskip",
                     fmt::format("first colour draw {} by NHLPORT_SKIP_CPASS: target {}x{} (gpu "
                                 "frame {})",
                                 skipped ? "skipped" : "kept (carries a clear)", w, h,
                                 VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed)));
    }
}

void NotePassDrawDetail(u64 vs_address, u64 ps_address, u32 num_indices, bool indexed,
                        bool indirect, bool skipped) {
    State& s = S();
    if (s.ds_path.empty() || !s.enabled.load(std::memory_order_relaxed)) {
        return;
    }
    const u64 frame = VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed);
    std::scoped_lock lk{s.ds_mutex};
    if (s.ds_last_frame != frame) {
        s.ds_last_frame = frame;
        ++s.ds_frames;
    }
    auto& a = s.ds[{vs_address, ps_address}];
    if (a.draws++ == 0) {
        a.first_frame = frame;
        a.last_frame = ~u64{0};
    }
    if (a.last_frame != frame) {
        a.last_frame = frame;
        ++a.frames;
    }
    a.indexed += indexed ? 1 : 0;
    a.skipped += skipped ? 1 : 0;
    if (indirect) {
        ++a.indirect;
        ++s.ds_hist[6];
        return;
    }
    a.idx_sum += num_indices;
    ++a.idx_draws;
    a.idx_min = std::min(a.idx_min, num_indices);
    a.idx_max = std::max(a.idx_max, num_indices);
    const u32 b = num_indices <= 6       ? 0
                  : num_indices <= 36    ? 1
                  : num_indices <= 300   ? 2
                  : num_indices <= 3000  ? 3
                  : num_indices <= 30000 ? 4
                                         : 5;
    ++s.ds_hist[b];
}

void NotePassTime(u64 ns, bool attributed) {
    State& s = S();
    if (!s.passes || !s.enabled.load(std::memory_order_relaxed)) {
        return;
    }
    if (attributed && s.pass_cur < s.pass_kind_count) {
        s.pass_kinds[s.pass_cur].ns += ns;
    } else {
        s.pass_unattr_ns += ns;
    }
}

void NoteComputeShortcut(const char* kind, u64 shader_hash, u64 target, std::string details) {
    State& s = S();
    if (!s.enabled.load(std::memory_order_relaxed)) {
        return;
    }
    bool first = false;
    u64 count = 0;
    {
        std::scoped_lock lk{s.shortcut_mutex};
        auto [it, is_new] =
            s.shortcuts.try_emplace(fmt::format("{} {:#x} {:#x}", kind, shader_hash, target));
        ShortcutRec& rec = it->second;
        if (is_new) {
            rec.kind = kind;
            rec.hash = shader_hash;
            rec.details = details;
            first = true;
        }
        count = ++rec.count;
    }
    if (first) {
        WriteStamped(s, "compute-shortcut",
                     fmt::format("{} cs {:#x} (gpu frame {}): {}", kind, shader_hash,
                                 VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed),
                                 details));
    }
    (void)count;
}

void NotePipelineCompile(bool compute, u64 hash, double ms) {
    C::pipeline_compiles.fetch_add(1, std::memory_order_relaxed);
    C::pipeline_compile_ns.fetch_add(u64(ms * 1e6), std::memory_order_relaxed);
    State& s = S();
    if (!s.enabled.load(std::memory_order_relaxed)) {
        return;
    }
    WriteStamped(s, "compile",
                 fmt::format("{} pipeline {:#x} {:.1f} ms (gpu frame {})",
                             compute ? "compute" : "graphics", hash, ms,
                             VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed)));
}

void NoteShaderCompile(std::string_view stage, u64 hash, double ms, bool permutation) {
    C::shader_compiles.fetch_add(1, std::memory_order_relaxed);
    C::shader_compile_ns.fetch_add(u64(ms * 1e6), std::memory_order_relaxed);
    State& s = S();
    if (!s.enabled.load(std::memory_order_relaxed)) {
        return;
    }
    WriteStamped(s, "compile",
                 fmt::format("{} shader {:#x}{} {:.1f} ms", stage, hash,
                             permutation ? " (permutation)" : "", ms));
}

void NoteLog(std::string_view log_class, int level, const char* file, int line, const char* func,
             std::string_view message) {
    State& s = S();
    if (!s.enabled.load(std::memory_order_relaxed)) {
        return;
    }
    // Warnings and errors from everywhere; renderer info lines too (they describe cache events).
    if (level < 3 && !(level == 2 && log_class.starts_with("Render"))) {
        return;
    }
    const u64 key = reinterpret_cast<u64>(file) ^ (u64(u32(line)) << 40);
    std::scoped_lock lk{s.sites_mutex};
    auto [it, is_new] = s.sites.try_emplace(key);
    LogSite& site = it->second;
    if (is_new) {
        site.cls = std::string(log_class);
        site.level = level;
        const std::string_view path{file};
        const auto slash = path.find_last_of("/\\");
        site.file = std::string(slash == std::string_view::npos ? path : path.substr(slash + 1));
        site.line = line;
        site.func = func ? func : "";
        site.first = std::string(message.substr(0, 200));
    }
    ++site.count;
    if (site.count <= 1 || (site.count & 15) == 0) {
        site.last = std::string(message.substr(0, 200));
    }
}

void OnGpuSubmit(u64 tick) {
    C::vk_submits.fetch_add(1, std::memory_order_relaxed);
    State& s = S();
    if (!s.enabled.load(std::memory_order_relaxed)) {
        return;
    }
    s.submit_ns[tick % TimelineRing].store(NowNs(), std::memory_order_relaxed);
}

void OnGpuComplete(u64 from_tick, u64 to_tick) {
    State& s = S();
    if (!s.enabled.load(std::memory_order_relaxed) || to_tick <= from_tick) {
        return;
    }
    if (to_tick - from_tick > TimelineRing) {
        from_tick = to_tick - TimelineRing;
    }
    const s64 now = NowNs();
    std::scoped_lock lk{s.tl_mutex};
    for (u64 t = from_tick + 1; t <= to_tick; ++t) {
        const s64 submit = s.submit_ns[t % TimelineRing].exchange(0, std::memory_order_relaxed);
        if (submit == 0 || submit > now) {
            continue;
        }
        const u64 lat = u64(now - submit);
        C::gpu_lat_ns.fetch_add(lat, std::memory_order_relaxed);
        C::gpu_lat_count.fetch_add(1, std::memory_order_relaxed);
        u64 cur_max = C::gpu_lat_max_ns.load(std::memory_order_relaxed);
        while (lat > cur_max &&
               !C::gpu_lat_max_ns.compare_exchange_weak(cur_max, lat, std::memory_order_relaxed)) {
        }
        const s64 busy_from = std::max(submit, s.last_complete_ns);
        if (now > busy_from) {
            C::gpu_busy_ns.fetch_add(u64(now - busy_from), std::memory_order_relaxed);
        }
        s.last_complete_ns = now;
    }
}

void SetVramProbe(VramProbe probe) {
    State& s = S();
    std::scoped_lock lk{s.probe_mutex};
    s.vram_probe = std::move(probe);
}

void SetScanRegionsProbe(ScanRegionsProbe probe) {
    State& s = S();
    std::scoped_lock lk{s.probe_mutex};
    s.scan_probe = std::move(probe);
}

void SetGuestMemProbe(GuestMemProbe probe) {
    State& s = S();
    std::scoped_lock lk{s.probe_mutex};
    s.guest_probe = std::move(probe);
}

void SetWindowProbe(WindowProbe probe) {
    State& s = S();
    std::scoped_lock lk{s.probe_mutex};
    s.window_probe = std::move(probe);
}

void SetHostCacheProbe(HostCacheProbe probe) {
    State& s = S();
    std::scoped_lock lk{s.probe_mutex};
    s.host_cache_probe = std::move(probe);
}

void SetGpuRefreshProbe(GpuRefreshProbe probe) {
    State& s = S();
    std::scoped_lock lk{s.probe_mutex};
    s.gpu_refresh_probe = std::move(probe);
}

void OnFramePresented(double dt_ms, u32 vo_width, u32 vo_height, u32 flip_pending,
                      u64 flip_count) {
    State& s = S();
    if (!s.enabled.load(std::memory_order_relaxed)) {
        return;
    }
    const Counters cur = Snapshot();
    const u64 proc_100ns = ProcessCpu100ns();
    const ProcMem pm = ProcessMemory();
    double key_ms[SlotCount];
    SampleKeyThreads(s, key_ms);
    if (!s.have_prev_frame || dt_ms < 0) {
        s.prev_frame = cur;
        s.prev_summary = cur;
        s.have_prev_frame = true;
        s.prev_proc_100ns = proc_100ns;
        s.prev_page_faults = pm.page_faults;
        return;
    }
    const Counters p = s.prev_frame; // copy: prev_frame is overwritten below
    const auto d = [&](u64 Counters::*m) { return cur.*m - p.*m; };

    const double t_s = Seconds(s);
    const double pipe_ms = double(d(&Counters::pipe_ns)) / 1e6;
    const double shader_ms = double(d(&Counters::shader_ns)) / 1e6;
    const double stall_ms = double(d(&Counters::stall_ns)) / 1e6;
    const double rb_wait_ms = double(d(&Counters::rb_wait_ns)) / 1e6;
    const u64 lat_count = d(&Counters::lat_count);
    const double lat_ms = lat_count ? double(d(&Counters::lat_ns)) / double(lat_count) / 1e6 : 0.0;
    const double lat_max_ms =
        double(C::gpu_lat_max_ns.exchange(0, std::memory_order_relaxed)) / 1e6;
    const double busy_ms = double(d(&Counters::busy_ns)) / 1e6;
    const u64 inval = d(&Counters::cpu_inval) + d(&Counters::cp_inval) + d(&Counters::gpu_inval);
    const u64 file_kb = d(&Counters::file_bytes) >> 10;
    const double audio_wait_ms = double(d(&Counters::audio_wait_ns)) / 1e6;
    const double cpu_ms = proc_100ns > s.prev_proc_100ns ? double(proc_100ns - s.prev_proc_100ns) / 1e4 : 0.0;
    const u64 pf_delta = pm.page_faults > s.prev_page_faults ? pm.page_faults - s.prev_page_faults : 0;
    const u64 scene = s.scene_packed.load(std::memory_order_relaxed);
    const u32 scene_w = u32(scene >> 32), scene_h = u32(scene & 0xffffffffu);
    const u32 rt_sizes = s.rt_sizes.load(std::memory_order_relaxed);
    const u32 rp = s.rp_last_frame.load(std::memory_order_relaxed);
    const u64 skipped = d(&Counters::skip_nopipe) + d(&Counters::skip_bind);
    u32 win_w = 0, win_h = 0;
    {
        WindowProbe probe;
        {
            std::scoped_lock lk{s.probe_mutex};
            probe = s.window_probe;
        }
        if (probe) {
            std::tie(win_w, win_h) = probe();
        }
    }
    const bool marker = s.marker_flag.exchange(0, std::memory_order_relaxed) != 0;

    s.prev_frame = cur;
    s.prev_proc_100ns = proc_100ns;
    s.prev_page_faults = pm.page_faults;

    u64 frame_no;
    bool scene_changed = false;
    bool stutter = false;
    bool report_stutter = false;
    bool report_drop = false;
    float median;
    {
        std::scoped_lock lk{s.frame_mutex};
        frame_no = ++s.frame_no;
        s.dts.push_back(float(dt_ms));
        s.recent[s.recent_pos++ % RecentFrames] = float(dt_ms);
        if (s.recent_pos % 30 == 0) {
            std::array<float, RecentFrames> tmp = s.recent;
            const size_t n = std::min<size_t>(s.recent_pos, RecentFrames);
            std::nth_element(tmp.begin(), tmp.begin() + n / 2, tmp.begin() + n);
            s.median_ms = tmp[n / 2];
        }
        median = s.median_ms;
        stutter = dt_ms > 100.0 || (dt_ms > 25.0 && dt_ms > 2.5 * median);
        if (stutter) {
            ++s.stutters_in_window;
            report_stutter = s.stutter_events_in_window++ < 40;
        }
        scene_changed = scene != s.last_scene;
        if (scene_changed) {
            const u64 old = s.last_scene;
            s.last_scene = scene;
            WriteStamped(s, "resolution",
                         fmt::format("scene {} -> {} (frame {}, gpu frame {}, {} render target sizes)",
                                     old ? Dim(old) : "none", scene ? Dim(scene) : "none", frame_no,
                                     cur.gpu_frame, rt_sizes));
        }
        const u64 window = (u64(win_w) << 32) | win_h;
        if (window != s.last_window) {
            s.last_window = window;
            WriteStamped(s, "window", fmt::format("window {}x{}, video out {}x{}", win_w, win_h,
                                                  vo_width, vo_height));
        }
        if (skipped) {
            const auto now = Clock::now();
            if (now - s.last_drop_event > std::chrono::seconds(5)) {
                s.last_drop_event = now;
                report_drop = true;
            }
        }
    }

    char flags[16];
    u32 nf = 0;
    const auto flag = [&](char c) {
        if (nf < sizeof(flags) - 1) {
            flags[nf++] = c;
        }
    };
    if (stutter) flag('S');
    if (d(&Counters::pipes) || d(&Counters::shaders)) flag('C');
    if (stall_ms > 2.0) flag('W');
    if (scene_changed) flag('R');
    if (d(&Counters::img_new) >= 20) flag('X');
    if (inval >= 50) flag('I');
    if (file_kb >= 512) flag('F');
    if (busy_ms >= 0.9 * dt_ms) flag('G');
    if (key_ms[SlotGpu] >= 0.9 * dt_ms) flag('T');
    if (skipped) flag('D');
    if (pf_delta >= 200) flag('P');
    if (d(&Counters::audio_out) > 0) {
        s.last_audio_t = t_s;
        s.audio_started = true;
    }
    if (s.audio_started && t_s - s.last_audio_t > 0.1) flag('A');
    if (flip_pending >= 3) flag('Q');
    if (marker) flag('M');
    flags[nf] = '\0';

    if (s.frames_csv) {
        std::string row;
        row.reserve(320);
        fmt::format_to(std::back_inserter(row),
                       "{},{:.3f},{:.2f},{},{},{},{},{},{},{},{},{:.2f},{},{:.2f},{},{:.2f},{},{},{:.2f},{},"
                       "{},{},{:.2f},{:.2f},{:.2f},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},"
                       "{},{},{},{},{},{},{},{:.2f},{:.2f},{:.2f},{:.2f},{:.2f},{:.2f},{:.2f},{},{},{},"
                       "{},{},{}\n",
                       frame_no, t_s, dt_ms, cur.gpu_frame, d(&Counters::gfx_submits),
                       d(&Counters::asc_submits), d(&Counters::draws), d(&Counters::dispatches),
                       d(&Counters::skip_nopipe), d(&Counters::skip_bind), d(&Counters::pipes), pipe_ms,
                       d(&Counters::shaders), shader_ms, d(&Counters::gpu_waits), stall_ms,
                       d(&Counters::readbacks), d(&Counters::rb_bytes) >> 10, rb_wait_ms,
                       d(&Counters::rb_cpu_w), d(&Counters::rb_cpu_r), d(&Counters::vk_submits), lat_ms,
                       lat_max_ms, busy_ms, d(&Counters::img_new), d(&Counters::img_freed),
                       VideoCore::Perf::tc_images.load(std::memory_order_relaxed), d(&Counters::tc_expand),
                       d(&Counters::tc_depth), d(&Counters::tc_overlap), d(&Counters::tc_incompat),
                       d(&Counters::cpu_inval), d(&Counters::cp_inval), d(&Counters::gpu_inval),
                       d(&Counters::refresh), d(&Counters::refresh_bytes) >> 10, d(&Counters::streamed),
                       d(&Counters::snapshots), scene_w, scene_h, rt_sizes, rp, vo_width, vo_height,
                       win_w, win_h, flip_pending, d(&Counters::file_reads), file_kb,
                       d(&Counters::audio_out), audio_wait_ms, cpu_ms, key_ms[SlotGpu],
                       key_ms[SlotPresent], key_ms[SlotSim], key_ms[SlotRender], key_ms[SlotJobs],
                       pf_delta, d(&Counters::cs_meta_clear), d(&Counters::cs_image_copy),
                       d(&Counters::cs_image_clear), d(&Counters::cs_hle), flags);
        // nhlport draw-phase profiler columns (ms per frame), inserted before the flags column.
        {
            std::string prof_cols;
            for (u32 i = 0; i < VideoCore::Perf::ProfPhaseCount; ++i) {
                fmt::format_to(std::back_inserter(prof_cols), "{:.3f},",
                               double(cur.prof[i] - p.prof[i]) / 1e6);
            }
            fmt::format_to(std::back_inserter(prof_cols), "{},{},{},",
                           d(&Counters::prof_draws), d(&Counters::prof_ind),
                           d(&Counters::prof_disp));
            for (u32 i = 0; i < VideoCore::Perf::ProfSubCount; ++i) {
                fmt::format_to(std::back_inserter(prof_cols), "{:.3f},",
                               double(cur.sub[i] - p.sub[i]) / 1e6);
            }
            fmt::format_to(std::back_inserter(prof_cols), "{},{},",
                           d(&Counters::stream_n), d(&Counters::stream_bytes) >> 10);
            // nhlport stage 10a: pipeline sub-timers (ms per frame) + calls + memo hits/misses.
            for (u32 i = 0; i < VideoCore::Perf::PipeSubCount; ++i) {
                fmt::format_to(std::back_inserter(prof_cols), "{:.3f},",
                               double(cur.pipe[i] - p.pipe[i]) / 1e6);
            }
            fmt::format_to(std::back_inserter(prof_cols), "{},{},{},", d(&Counters::pipe_calls),
                           d(&Counters::pipe_hit), d(&Counters::pipe_miss));
            const size_t flags_at = row.rfind(',') + 1;
            row.insert(flags_at, prof_cols);
            // nhlport draw recorder thread: appended after the flags column.
            row.insert(row.size() - 1,
                       fmt::format(",{},{},{:.3f},{},{:.3f}", d(&Counters::dt_draws),
                                   d(&Counters::dt_waits),
                                   double(d(&Counters::dt_wait_ns)) / 1e6, d(&Counters::dt_full),
                                   double(d(&Counters::dt_busy_ns)) / 1e6));
            // nhlport speed switches: lookups and differences, then the state (speed_switch.h).
            row.insert(row.size() - 1,
                       fmt::format(",{},{},{},{},{},{},{}", d(&Counters::sw_finds),
                                   d(&Counters::sw_long), d(&Counters::sw_shelf_diff),
                                   d(&Counters::sw_memo_hit), d(&Counters::sw_memo_miss),
                                   d(&Counters::sw_memo_diff), VideoCore::Speed::StateBits()));
        }
        std::scoped_lock lk{s.frame_mutex};
        s.frames_buf += row;
    }

    // Worst-frame list and stutter events.
    FrameRec rec{};
    rec.frame = frame_no;
    rec.t_s = t_s;
    rec.dt_ms = dt_ms;
    rec.pipe_ms = pipe_ms + shader_ms;
    rec.stall_ms = stall_ms;
    rec.rb_wait_ms = rb_wait_ms;
    rec.gpu_busy_ms = busy_ms;
    rec.gpu_thr_ms = key_ms[SlotGpu];
    rec.jobs_ms = key_ms[SlotJobs];
    rec.pipes = u32(d(&Counters::pipes) + d(&Counters::shaders));
    rec.readbacks = u32(d(&Counters::readbacks));
    rec.img_new = u32(d(&Counters::img_new));
    rec.inval = u32(inval);
    rec.file_kb = u32(file_kb);
    rec.scene_w = scene_w;
    rec.scene_h = scene_h;
    std::memcpy(rec.flags, flags, sizeof(rec.flags));
    {
        std::scoped_lock lk{s.frame_mutex};
        if (s.worst.size() < WorstFrames) {
            s.worst.push_back(rec);
        } else {
            auto min_it = std::min_element(s.worst.begin(), s.worst.end(),
                                           [](const FrameRec& a, const FrameRec& b) {
                                               return a.dt_ms < b.dt_ms;
                                           });
            if (min_it->dt_ms < dt_ms) {
                *min_it = rec;
            }
        }
    }
    if (report_stutter) {
        WriteStamped(s, "stutter",
                     fmt::format("frame {} {:.1f} ms (median {:.1f}): compiles {} ({:.1f} ms), gpu stall "
                                 "{:.1f} ms ({} waits), readbacks {} ({} KB, wait {:.1f} ms), images +{} "
                                 "-{}, inval cpu {} cp {} gpu {}, uploads {} ({} KB), file {} KB, audio "
                                 "wait {:.1f} ms, gpu busy {:.1f} ms lat {:.1f}/{:.1f} ms, cpu {:.1f} ms "
                                 "(gpu thread {:.1f}, present {:.1f}, sim {:.1f}, render {:.1f}, jobs "
                                 "{:.1f}), page faults {}, flip pending {}, scene {}, flags {}",
                                 frame_no, dt_ms, median, rec.pipes, rec.pipe_ms, stall_ms,
                                 d(&Counters::gpu_waits), rec.readbacks, d(&Counters::rb_bytes) >> 10,
                                 rb_wait_ms, rec.img_new, d(&Counters::img_freed),
                                 d(&Counters::cpu_inval), d(&Counters::cp_inval),
                                 d(&Counters::gpu_inval), d(&Counters::refresh),
                                 d(&Counters::refresh_bytes) >> 10, file_kb, audio_wait_ms, busy_ms,
                                 lat_ms, lat_max_ms, cpu_ms, key_ms[SlotGpu], key_ms[SlotPresent],
                                 key_ms[SlotSim], key_ms[SlotRender], key_ms[SlotJobs], pf_delta,
                                 flip_pending, Dim(scene), flags));
    }
    if (report_drop) {
        WriteStamped(s, "glitch",
                     fmt::format("draws dropped in frame {}: no-pipeline {} bind-fail {} (of {} draws + "
                                 "{} dispatches); such frames are missing geometry or effects",
                                 frame_no, d(&Counters::skip_nopipe), d(&Counters::skip_bind),
                                 d(&Counters::draws), d(&Counters::dispatches)));
    }
    if (marker) {
        WriteStamped(s, "marker",
                     fmt::format("frame {} after marker: {:.1f} ms, scene {}, flags {}", frame_no,
                                 dt_ms, Dim(scene), flags));
    }
    (void)flip_count;
}

} // namespace Diag
