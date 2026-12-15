// SPDX-FileCopyrightText: Copyright 2026 nhlport
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <mutex>
#include <string>
#include <utility>
#include <vector>
#include "common/types.h"

// nhlport: cheap global counters read by the periodic frame statistics (videoout driver).
namespace VideoCore::Perf {

inline std::atomic<u64> gpu_waits{0};      ///< Scheduler::Finish calls (CPU waited for the GPU)
inline std::atomic<u64> readback_calls{0}; ///< BufferCache::DownloadMemory with data
inline std::atomic<u64> readback_bytes{0}; ///< bytes copied GPU -> CPU by readbacks
inline std::atomic<u64> tc_expand{0};        ///< TextureCache::ExpandImage (image recreated larger)
inline std::atomic<u64> tc_overlap{0};       ///< TextureCache::ResolveOverlap calls
inline std::atomic<u64> tc_depth_recreate{0}; ///< ResolveDepthOverlap recreated an image (copy)
inline std::atomic<u64> tc_images{0};        ///< registered images (live)
inline std::atomic<u64> tc_depth_skip{0};    ///< depth<->colour recreations that skipped the content copy
inline std::atomic<u64> tc_stale_alias{0};   ///< (unused) stale larger images dropped
inline std::atomic<u64> tc_right_view{0};    ///< requested image served as a mip/slice view of a larger cached image
inline std::atomic<u64> tc_left_copy{0};     ///< cached image copied into a larger merged image (CopyMip)
inline std::atomic<u64> draw_skip_pipeline{0}; ///< draws/dispatches skipped: no pipeline (key refresh failed)
inline std::atomic<u64> draw_skip_bind{0};     ///< draws/dispatches skipped: BindResources failed
inline std::atomic<u64> tc_incompatible{0};    ///< FindImage: cached image format incompatible -> null image
inline std::atomic<u64> draws{0};              ///< Rasterizer::Draw / DrawIndirect calls (before filtering)
inline std::atomic<u64> dispatches{0};         ///< Rasterizer::DispatchDirect / DispatchIndirect calls
inline std::atomic<u64> tc_created{0};         ///< images registered (cumulative)
inline std::atomic<u64> sched_submits{0};      ///< Scheduler::SubmitExecution calls (ticks)
// nhlport draw thread (NHLPORT_DRAW_THREAD=1)
inline std::atomic<u64> dt_draws{0};    ///< draws handed to the recorder thread
inline std::atomic<u64> dt_waits{0};    ///< GPU thread waited for the recorder to drain
inline std::atomic<u64> dt_wait_ns{0};  ///< ... time spent waiting
inline std::atomic<u64> dt_full{0};     ///< hand-offs that waited because the queue was full
inline std::atomic<u64> dt_busy_ns{0};  ///< recorder thread time spent recording
inline std::atomic<u64> gpu_stall_ns{0};       ///< time the GPU thread spent in emulator stalls (GPU waits, pipeline compiles)
inline std::atomic<u64> readback_tick_known{0}; ///< readbacks whose source submission tick was known
inline std::atomic<u64> readback_tick_old{0};   ///< ... and already submitted earlier (no flush needed)
inline std::atomic<u64> gpu_inval_skipped{0};   ///< small buffer writes into live targets not treated as image data
inline std::atomic<u64> streamed_images{0};     ///< images switched to per-frame upload (CPU streamed)
inline std::atomic<u64> tc_alias_pick{0};      ///< FindImage: several exact-match candidates at one address
inline std::atomic<u64> tc_target_copy{0};     ///< left overlap: bound target copied into the merged image
inline thread_local u32 current_pm4 = 0xffffffffu; ///< PM4 opcode being processed on this thread
inline std::atomic<u32> draw_trace{0};  ///< per-draw / image lifetime logging active (frame trace)
/// nhlport: guest addresses of images to dump once as raw files (captures/dumpimage trigger);
/// the rasterizer checks the bound images of every draw / dispatch while dump_pending != 0.
inline std::mutex dump_mutex;
inline std::vector<u64> dump_image_addrs;
inline std::vector<u32> dump_image_draws; ///< per address: 0 = first binding, N = after N-th target draw
inline std::atomic<u32> dump_pending{0};
/// nhlport: hotkey capture (F1 with diagnostics on, sdl_window.cpp): draw log for the next N frames
/// and a raw dump of every image bound to the next dispatch of the compute shader with this hash
/// (the UI composite by default).
inline std::atomic<u32> trace_request{0};
inline std::atomic<u64> dump_cs_hash{0};
inline std::atomic<u32> dump_cs_pending{0};
/// nhlport: "addr:N" requests only start counting target draws from this gpu frame on, so the
/// N-th draw is the N-th one of a frame regardless of when the trigger file was noticed.
inline std::atomic<u64> dump_start_frame{0};
/// nhlport: "addr size" lines from captures/dumpbuffer -> the GPU copy of that range is written
/// to captures/buf_<addr>_<size>_f<frame>.raw by the GPU thread.
inline std::vector<std::pair<u64, u32>> dump_buffer_reqs;
inline std::atomic<u32> dump_buffer_pending{0};

inline std::mutex draw_log_mutex;
inline std::vector<std::string> draw_log; ///< buffered draw / image lifetime lines (flushed to a file)
inline void DrawLog(std::string&& line) {
    std::scoped_lock lk{draw_log_mutex};
    draw_log.push_back(std::move(line));
}
inline std::atomic<u64> gpu_frame{0};   ///< flips processed by the GPU thread (frame index for logs)
inline thread_local u32 last_free_reason = 0xffffffffu; ///< FreeReason noted before FreeImage
inline thread_local const void* current_request = nullptr; ///< ImageInfo* being resolved (trace)
inline thread_local u32 current_binding = 0xffffffffu;    ///< BindingType being resolved (trace)
inline thread_local const char* inval_source = "?";     ///< who invalidates images from the GPU (trace)
inline std::atomic<u64> draw_index{0};                   ///< draws+dispatches logged so far (trace)

/// Why the texture cache freed an image (per-frame trace).
enum FreeReason : u32 {
    FreePoolAlias,     ///< equal address, different block size (pool reuse)
    FreeDepthRecreate, ///< depth<->colour recreation
    FreeExpand,        ///< replaced by a larger image (ExpandImage)
    FreeLeftTarget,    ///< subresource bound as target, larger image requested
    FreeLeftCopy,      ///< subresource copied into the larger image
    FreeRightChance,   ///< chance overlap inside a cached image
    FreeResolveFailed, ///< FindImage picked an image with fewer resources
    FreeGc,            ///< garbage collector
    FreeUnmap,         ///< memory unmapped
    FreeTileMode,      ///< equal address, different tiling mode
    FreeReasonCount,
};
inline std::atomic<u64> tc_free[FreeReasonCount]{};
inline void NoteFree(FreeReason reason) {
    tc_free[reason].fetch_add(1, std::memory_order_relaxed);
    last_free_reason = reason;
}

/// nhlport draw-phase profiler (2026-12-02): where the GPU command thread spends its time per
/// draw. Only the GPU thread writes (plain load+store, no lock prefix); the diag thread reads.
/// Off unless NHLPORT_DRAW_PROF=1. Written to nhl24_diag.log ("drawprof" every summary) and as
/// p_* columns of nhl24_frames.csv.
enum ProfPhase : u32 {
    ProfPop,        ///< Draw: scheduler.PopPendingOperations
    ProfFilter,     ///< Draw: FilterDraw (incl. depth/stencil override copies)
    ProfPipeline,   ///< Draw: pipeline_cache.GetGraphicsPipeline (key refresh + lookup/compile)
    ProfTargets,    ///< Draw: PrepareRenderState (colour/depth target image lookups)
    ProfBuffers,    ///< Draw: BindBuffers of all stages (buffer cache lookups, uploads)
    ProfTextures,   ///< Draw: BindTextures of all stages (texture cache lookups)
    ProfDma,        ///< Draw: SynchronizeDmaBuffers
    ProfBegin,      ///< Draw: Rasterizer::BeginRendering (target views, layouts)
    ProfVertex,     ///< Draw: BindVertexBuffers + BindIndexBuffer (lookups + bind commands)
    ProfBarrier,    ///< Draw: runtime.FlushBarriers
    ProfDesc,       ///< Draw: pipeline->BindResources (push constants + descriptors)
    ProfDynamic,    ///< Draw: UpdateDynamicState (state compute + commit commands)
    ProfRenderPass, ///< Draw: scheduler.BeginRendering
    ProfCmd,        ///< Draw: bindPipeline + draw command (+ trace)
    ProfReset,      ///< Draw: ResetBindings
    ProfIndirect,   ///< whole DrawIndirect calls
    ProfDispatch,   ///< whole DispatchDirect / DispatchIndirect calls
    ProfPhaseCount,
};
inline constexpr const char* ProfPhaseNames[ProfPhaseCount] = {
    "pop",     "filter",  "pipeline", "targets", "buffers",    "textures", "dma",   "begin",
    "vertex",  "barrier", "desc",     "dynamic", "renderpass", "cmd",      "reset", "indirect",
    "dispatch"};
inline std::atomic<u64> prof_ns[ProfPhaseCount]{};
inline std::atomic<u64> prof_draws{0};    ///< direct draws profiled
inline std::atomic<u64> prof_indirect{0}; ///< indirect draws profiled
inline std::atomic<u64> prof_dispatch{0}; ///< dispatches profiled
inline const bool prof_on = [] {
    const char* v = std::getenv("NHLPORT_DRAW_PROF");
    return v && v[0] == '1'; // off by default since stage 20: ~15 clock reads per draw
}();
/// Finer timers inside some phases (not part of the direct-draw total).
enum ProfSub : u32 {
    SubTgtFind,    ///< targets: FindImage (or memo hit)
    SubTexFind,    ///< textures pass 1: FindImage (or memo hit) + associated depth
    SubTexView,    ///< textures pass 2: FindTexture (refresh check + view)
    SubTexTransit, ///< textures pass 2: layout transitions
    SubBufStream,  ///< buffers: ObtainBuffer that copied into the stream buffer
    SubBufArena,   ///< buffers: ObtainBuffer from an arena (sync from guest memory)
    SubBufSpecial, ///< buffers: GDS / flatbuf / clip planes / other special buffers
    SubBufInval,   ///< buffers: InvalidateMemoryFromGPU for written buffers
    SubBufAccess,  ///< buffers: IsBufferAccessed (barrier tracking)
    ProfSubCount,
};
inline constexpr const char* ProfSubNames[ProfSubCount] = {
    "tgt-find", "tex-find", "tex-view", "tex-transit", "buf-stream",
    "buf-arena", "buf-special", "buf-inval", "buf-access"};
inline std::atomic<u64> prof_sub_ns[ProfSubCount]{};
/// The fine sub-timers cost ~0.5-0.8 us/draw, so they are off unless NHLPORT_DRAW_PROF_SUB=1
/// (stage 7, 2026-12-02). The phase timers (NHLPORT_DRAW_PROF) are unaffected.
inline const bool prof_sub_on = [] {
    const char* v = std::getenv("NHLPORT_DRAW_PROF_SUB");
    return prof_on && v && v[0] == '1';
}();
inline std::atomic<u64> prof_stream_n{0};     ///< stream-buffer copies in draws
inline std::atomic<u64> prof_stream_bytes{0}; ///< bytes copied into the stream buffer in draws
inline std::atomic<u64> prof_arena_n{0};      ///< arena buffer bindings in draws

inline u64 ProfNow() {
    return u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
                   .count());
}
inline void ProfAdd(std::atomic<u64>& a, u64 v) {
    a.store(a.load(std::memory_order_relaxed) + v, std::memory_order_relaxed);
}
/// Sub-phase timing: t0 = ProfT(on); ... ProfSubAdd(on, sub, t0).
inline u64 ProfT(bool on) {
    return (on && prof_sub_on) ? ProfNow() : 0;
}
inline void ProfSubAdd(bool on, ProfSub sub, u64 t0) {
    if (on && prof_sub_on) {
        ProfAdd(prof_sub_ns[sub], ProfNow() - t0);
    }
}

/// nhlport stage 10a (2026-12-02): timers inside GetGraphicsPipeline (NHLPORT_PIPE_PROF=1) and
/// the last-key pipeline memo (on unless NHLPORT_PIPE_MEMO=0). Timers off by default. GPU thread only.
enum PipeSub : u32 {
    PipeKey,    ///< RefreshGraphicsKey first pass (memset + register reads)
    PipeRtInfo, ///< BuildRuntimeInfo for each stage
    PipeSpec,   ///< rest of GetProgram: program lookup, StageSpecialization, permutation find
    PipeKey2,   ///< after the stages: vertex formats + second colour pass
    PipeLookup, ///< hash + graphics_pipelines lookup (or the memo compare on a hit)
    PipeSubCount,
};
inline constexpr const char* PipeSubNames[PipeSubCount] = {"key", "rtinfo", "spec", "key2",
                                                           "lookup"};
inline std::atomic<u64> pipe_sub_ns[PipeSubCount]{};
inline std::atomic<u64> pipe_calls{0};     ///< timed GetGraphicsPipeline calls (no compiles)
inline std::atomic<u64> pipe_memo_hit{0};  ///< last-key memo: key equal to the last one
inline std::atomic<u64> pipe_memo_miss{0}; ///< last-key memo: map lookup needed
inline const bool pipe_prof_on = [] {
    const char* v = std::getenv("NHLPORT_PIPE_PROF");
    return v && v[0] == '1';
}();
/// Stage 10a result: memo ON by default (safe: same memcmp equality the map uses; ~0.1 us/draw).
inline const bool pipe_memo_on = [] {
    const char* v = std::getenv("NHLPORT_PIPE_MEMO");
    return !(v && v[0] == '0');
}();
/// nhlport stage 10b (2026-12-02): GetProgram speedups, both OFF by default (A/B switches).
/// NHLPORT_SPEC_MEMO=1: per-program input memo (identical runtime info + bindings start +
///   program base + flattened user data -> same permutation as last time; skips building the
///   StageSpecialization and the permutation find). VS with a fetch shader and tess stages are
///   skipped (their specialization also reads guest memory).
/// NHLPORT_SPEC_FAST=1: probe the program's last matched permutation before the full find.
/// NHLPORT_SPEC_FAST=2: verify mode: probe AND full find, use the find result, count when the
///   probe matched a different permutation than the find (= when mode 1 would differ).
inline const bool spec_memo_on = [] {
    const char* v = std::getenv("NHLPORT_SPEC_MEMO");
    return v && v[0] == '1';
}();
inline const int spec_fast_mode = [] {
    const char* v = std::getenv("NHLPORT_SPEC_FAST");
    return (v && (v[0] == '1' || v[0] == '2')) ? v[0] - '0' : 0;
}();
enum SpecCount : u32 {
    SpecMemoHit,   ///< memo: inputs equal to a stored entry
    SpecMemoMiss,  ///< memo: no entry matched
    SpecMemoSkip,  ///< memo: not usable for this program (fetch VS, tess, big user data)
    SpecFinds,     ///< full permutation scans
    SpecFindCmp,   ///< spec comparisons done by the full scans
    SpecFastHit,   ///< probe of the last matched permutation matched
    SpecFastDiff,  ///< verify mode: probe matched but the scan picked another permutation
    SpecNewPerm,   ///< no permutation matched -> new module compiled
    SpecCtorNs,    ///< StageSpecialization build time (graphics, NHLPORT_PIPE_PROF=1 only)
    SpecFindNs,    ///< probe + scan time (graphics, NHLPORT_PIPE_PROF=1 only)
    SpecPerms,     ///< sum of permutation counts at find time (avg permutations per program)
    SpecCountN,
};
inline std::atomic<u64> spec_count[SpecCountN]{};
/// nhlport stage 11a (2026-12-02): timers inside the buffers phase (NHLPORT_BUF_PROF=1, needs the
/// draw profiler; off by default). Draw buffer bindings only (BindBuffers), GPU thread only.
inline const bool buf_prof_on = [] {
    const char* v = std::getenv("NHLPORT_BUF_PROF");
    return v && v[0] == '1';
}();
inline bool bufin_active = false; ///< inside a profiled BindBuffers (GPU thread only)
enum BufIn : u32 {
    BiClamp,     ///< BindBuffers: GetSharp + ClampRangeSize (memory map lookup)
    BiGpuMod,    ///< ObtainBuffer: IsRegionGpuModified check (stream-path test)
    BiMap,       ///< stream: stream_buffer.Map
    BiCopy,      ///< stream: CopySparseMemory (guest read incl. page faults)
    BiCommit,    ///< stream: Commit
    BiGet,       ///< arena: GetArena
    BiResident,  ///< arena: EnsureResident
    BiSync,      ///< arena: SynchronizeMemory (tracker walk + uploads)
    BiWrite,     ///< arena: gpu_modified_ranges.Add + NoteGpuWrite (written buffers)
    BiRest,      ///< BindBuffers: rest of the arena/stream binding (offsets, emplace, set_write)
    BiSyncImg,   ///< part of "sync": texel image sync (memo + IsMeta + FindImageFromRange + copy)
    BiSyncWalk,  ///< part of "sync": memory_tracker ForEachUploadRange (incl. re-protect)
    BiSyncProt,  ///< part of "walk": page (re)protect system calls made by the sync
    BiSyncUpCopy,   ///< part of "sync": uploads, guest -> staging copy (CopySparseMemory)
    BiSyncUpSubmit, ///< part of "sync": uploads, staging request + flush + CopyBuffer
    BiTimeCount,
    // counters (not ns)
    BiSyncCalls = BiTimeCount, ///< arena syncs
    BiSyncUploads,             ///< syncs that uploaded something
    BiSyncBytes,               ///< bytes uploaded by syncs
    BiSyncImage,               ///< texel-buffer syncs that went through SynchronizeMemoryFromImage
    BiWritten,                 ///< written (storage) arena binds
    BiStreamN,                 ///< stream copies hashed
    BiStreamRepeat,            ///< stream copy with same address+size+bytes as the last one there
    BiStreamRepeatBytes,       ///< bytes in those repeats
    BiStreamSameFrame,         ///< repeats whose previous copy was in the same GPU frame
    // stage 11b: texel image sync outcomes (SynchronizeMemoryFromImage)
    BiImgMeta,     ///< HTile / CMask fill
    BiImgNone,     ///< no metadata surface and no image keyed at the address (memo-able)
    BiImgFiltered, ///< images keyed there but none picked (not downloadable / ambiguous) or FMask
    BiImgOutside,  ///< image picked but view outside it / out of arena bounds / no mips
    BiImgCopy,     ///< image tiled into the buffer
    BiImgMemoHit,  ///< memo said "nothing to do" (NHLPORT_SYNC_MEMO=1 skips the lookups)
    BiImgMemoDiff, ///< verify mode: memo hit but the full path did something (must stay 0)
    // stage 11c: tracker walk details
    BiSyncProtCalls, ///< protect system calls made inside a profiled sync
    BiSyncProtBytes, ///< bytes (re)protected by them
    BiSyncWalkHit,   ///< tracker walks that found CPU-modified pages (= uploads)
    // stage 11d-0 (2026-12-03): re-protect sizing, counters only (NHLPORT_BUF_PROF=1). All arena
    // syncs on the GPU thread (draws + dispatches), not just profiled draws.
    BiRpWalks,        ///< arena sync walks (SynchronizeMemory)
    BiRpUploads,      ///< ... that uploaded something
    BiRpProtCalls,    ///< protect system calls made by those walks
    BiRpProtPages,    ///< pages re-protected by those walks (stamped with the GPU frame)
    BiRpReWalks,      ///< walks covering pages re-protected earlier in the same GPU frame and still
                      ///< clean (= would upload again if re-protects were deferred to frame end)
    BiRpRePages,      ///< those pages, summed over walks
    BiRpExtraUploads, ///< re-walks that uploaded nothing today (= extra upload calls when batched)
    BiRpDirtied,      ///< pages turned CPU-dirty (faults / invalidates), any thread
    BiRpHot0,         ///< ... that were re-protected in the same GPU frame
    BiRpHot1,         ///< ... that were re-protected in the previous GPU frame
    BiCountN,
};
inline constexpr const char* BufInNames[BiTimeCount] = {
    "clamp", "gpumod", "map", "copy", "commit", "get", "resident", "sync", "write", "rest",
    "sync_img", "sync_walk", "sync_prot", "sync_upcopy", "sync_upsubmit"};
/// nhlport stage 11c: set on the GPU thread around a profiled tracker walk, so the page manager
/// can time its protect calls without counting other threads.
inline thread_local bool sync_walk_active = false;
/// nhlport stage 11d-0: set on the GPU thread around every arena sync walk when NHLPORT_BUF_PROF=1
/// (stamps re-protected pages, counts walks over same-frame re-protected pages).
inline thread_local bool rp_walk_active = false;
inline thread_local u64 rp_acc_extra = 0; ///< same-frame re-protected clean pages seen by this walk
/// nhlport stage 11b (2026-12-03): texel image sync memo. NHLPORT_SYNC_MEMO=1 remembers addresses
/// with no metadata surface and no image keyed there, valid while TextureCache::SyncGeneration()
/// is unchanged, and skips IsMeta + FindImageFromRange for them; =2 verify (memo looked up, full
/// path still run, disagreements counted). Off by default.
inline const int sync_memo_mode = [] {
    const char* v = std::getenv("NHLPORT_SYNC_MEMO");
    if (!v) {
        return 0;
    }
    return v[0] == '1' ? 1 : v[0] == '2' ? 2 : 0;
}();
inline std::atomic<u64> sync_memo_diffs{0}; ///< verify-mode disagreements (always counted)
inline std::atomic<u64> bufin[BiCountN]{};
inline u64 BiT() {
    return bufin_active ? ProfNow() : 0;
}
inline void BiAdd(BufIn k, u64 t0) {
    if (bufin_active) {
        ProfAdd(bufin[k], ProfNow() - t0);
    }
}
inline u64 pipe_t = 0;         ///< last lap time (GPU thread only)
inline bool pipe_active = false; ///< inside a graphics lookup (GetProgram is shared with compute)
inline void PipeStart() {
    pipe_active = pipe_prof_on;
    if (pipe_active) {
        pipe_t = ProfNow();
    }
}
inline void PipeLap(PipeSub s) {
    if (pipe_active) {
        const u64 n = ProfNow();
        ProfAdd(pipe_sub_ns[s], n - pipe_t);
        pipe_t = n;
    }
}

/// Lap timer: Lap(p) adds the time since the last lap to phase p.
struct ProfLap {
    u64 t = prof_on ? ProfNow() : 0;
    void Lap(ProfPhase p) {
        if (prof_on) {
            const u64 n = ProfNow();
            ProfAdd(prof_ns[p], n - t);
            t = n;
        }
    }
    void Restart() {
        if (prof_on) {
            t = ProfNow();
        }
    }
};
/// Scope timer: adds its whole lifetime to one phase and counts one call.
struct ProfScope {
    ProfPhase phase;
    std::atomic<u64>& calls;
    u64 t;
    ProfScope(ProfPhase p, std::atomic<u64>& c) : phase{p}, calls{c}, t{prof_on ? ProfNow() : 0} {}
    ~ProfScope() {
        if (prof_on) {
            ProfAdd(prof_ns[phase], ProfNow() - t);
            ProfAdd(calls, 1);
        }
    }
};

} // namespace VideoCore::Perf
