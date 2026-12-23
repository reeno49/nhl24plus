// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/recursive_lock.h"
#include "common/shared_first_mutex.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/page_manager.h"
#include "video_core/perf_counters.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/desc_memo.h"
#include "video_core/texture_cache/texture_cache.h"

#include <memory>

namespace Vulkan::PassInspect {
struct State; // nhlport stage 15 pass inspector (pass_inspector.h)
struct PassRec;
} // namespace Vulkan::PassInspect

namespace AmdGpu {
struct Liverpool;
}

namespace Core {
class MemoryManager;
}

namespace Vulkan {

class GraphicsPipeline;
class Runtime;

class Rasterizer {
public:
    explicit Rasterizer(const Instance& instance, Scheduler& scheduler, Runtime& runtime,
                        AmdGpu::Liverpool* liverpool);
    ~Rasterizer();

    [[nodiscard]] Scheduler& GetScheduler() noexcept {
        return scheduler;
    }

    [[nodiscard]] Runtime& GetRuntime() noexcept {
        return runtime;
    }

    [[nodiscard]] VideoCore::BufferCache& GetBufferCache() noexcept {
        return buffer_cache;
    }

    [[nodiscard]] VideoCore::TextureCache& GetTextureCache() noexcept {
        return texture_cache;
    }

    void Draw(bool is_indexed, u32 index_offset = 0);
    void DrawIndirect(bool is_indexed, VAddr arg_address, u32 offset, u32 size, u32 max_count,
                      VAddr count_address, u16 vertex_sgpr_offset, u16 instance_sgpr_offset);

    void DispatchDirect();
    void DispatchIndirect(VAddr address, u32 offset, u32 size);

    void ScopeMarker(fmt::string_view fmt, fmt::format_args args, auto&& func) {
        if (host_markers_enabled) {
            ScopeMarkerBegin(fmt::vformat(fmt, args));
            func();
            ScopeMarkerEnd();
        } else {
            func();
        }
    }

    void ScopeMarkerBegin(const std::string_view& str, bool from_guest = false);
    void ScopeMarkerEnd(bool from_guest = false);
    void ScopedMarkerInsert(const std::string_view& str, bool from_guest = false);
    void ScopedMarkerInsertColor(const std::string_view& str, const u32 color,
                                 bool from_guest = false);

    void FillBuffer(VAddr address, u32 num_bytes, u32 value, bool is_gds);
    void CopyBuffer(VAddr dst, VAddr src, u32 num_bytes, bool dst_gds, bool src_gds);
    /// nhlport: PM4 WRITE_DATA into guest memory without faulting on GPU-tracked pages.
    void InlineData(VAddr address, const void* data, u32 num_bytes);
    u32 ReadDataFromGds(u32 gsd_offset);
    bool InvalidateMemory(VAddr addr, u64 size, bool assume_locks = false);
    bool ReadMemory(VAddr addr, u64 size, bool assume_locks = false);
    bool IsMapped(VAddr addr, u64 size);
    void MapMemory(VAddr addr, u64 size);
    void RegisterMemory(VAddr addr, u64 size);
    void UnmapMemory(VAddr addr, u64 size);

    u64 Flush();
    void Finish();
    void OnSubmit();
    void OnFence();

    PipelineCache& GetPipelineCache() {
        return pipeline_cache;
    }

    template <typename Func>
    void ForEachMappedRangeInRange(VAddr addr, u64 size, Func&& func) {
        const auto range = decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);
        Common::RecursiveSharedLock lock{mapped_ranges_mutex};
        for (const auto& mapped_range : (mapped_ranges & range)) {
            func(mapped_range);
        }
    }

    std::thread::id GetGpuCommandProcessorThread();
#ifdef __linux__
    u32 GetGpuCommandProcessorThreadId();
#endif

private:
    void PrepareRenderState(const GraphicsPipeline* pipeline);
    RenderState BeginRendering(const GraphicsPipeline* pipeline);
    void Resolve();
    void DepthStencilCopy(bool is_depth, bool is_stencil);
    void EliminateFastClear();
    /// nhlport: fast-clear value of a colour buffer, with diagnostics for targets whose CMASK a
    /// shader reads (see TextureCache::MarkMetaShaderRead).
    vk::ClearValue ColorClearValue(const AmdGpu::ColorBuffer& col_buf) const;

    void UpdateDynamicState(const GraphicsPipeline* pipeline, bool is_indexed,
                            RecordedDraw* rec = nullptr) const;
    void UpdateViewportScissorState() const;
    void UpdateDepthStencilState() const;
    void UpdatePrimitiveState(bool is_indexed) const;
    void UpdateRasterizationState() const;
    void UpdateColorBlendingState(const GraphicsPipeline* pipeline) const;

    bool FilterDraw();
    /// nhlport stage 14: true when the bound targets are depth-only (no colour target written)
    /// per the registers; reg_w/reg_h get the depth buffer size from the registers.
    bool RegsDepthOnly(u32& reg_w, u32& reg_h) const;
    /// nhlport stage 14b: NHLPORT_SKIP_PASS - drop draws into depth-only passes of listed sizes
    /// (w/h = depth buffer size from RegsDepthOnly).
    bool SkipPassDraw(u32 w, u32 h);
    /// nhlport stage 14c: one gate for every pass switch (depth-only skip + warm-up, colour pass
    /// skip, per-draw stats). True = drop this draw.
    bool PassGate(bool is_indexed, bool indirect);
    /// nhlport stage 14c: NHLPORT_SKIP_CPASS - drop draws whose written colour targets all have
    /// a listed size (draws carrying a colour/depth clear are kept).
    bool SkipColourPassDraw();
    /// nhlport stage 14c: NHLPORT_SKIP_WARMUP - true while the target (address + extent hint)
    /// has been drawn normally in fewer than skip_warmup GPU frames.
    bool WarmingUp(u64 address, u32 extent, u32 reg_w, u32 reg_h, bool colour);

    /// nhlport stage 15 pass inspector (NHLPORT_PASS_INSPECT=1; everything below is a no-op
    /// when it is off). GPU thread only.
    /// Draw: after PrepareRenderState, before BindResources (targets known, nothing bound yet).
    void InspectBeginDraw(const GraphicsPipeline* pipeline);
    /// Dispatch: at the top of BindResources (after the fast paths).
    void InspectBeginCompute();
    /// BindTextures: an image the current draw/dispatch samples (written = storage write).
    void InspectImage(VideoCore::ImageId image_id, bool written);
    /// PassGate: the live toggle-file rules. True = drop the draw.
    bool InspectRuleSkip(bool depth_only, u32 reg_w, u32 reg_h);
    void InspectNewFrame(u64 frame);
    void InspectClosePass();
    void InspectCheckFiles(bool force);
    void InspectDumpPass(const PassInspect::PassRec& pass);
    void InspectWriteFrame(std::vector<PassInspect::PassRec>& passes, u64 frame,
                           const std::vector<PassInspect::PassRec>& next);

    void BindBuffers(const Shader::Info& stage, Shader::Backend::Bindings& binding,
                     Shader::PushData& push_data);
    void BindTextures(const Shader::Info& stage, Shader::Backend::Bindings& binding);
    bool BindResources(const Pipeline* pipeline);

    void BindVertexBuffers(const GraphicsPipeline* pipeline, RecordedDraw* rec = nullptr);
    void BindIndexBuffer(u32 index_offset = 0, RecordedDraw* rec = nullptr);
    void DrawRecorded(const GraphicsPipeline* pipeline, const RenderState& state, bool is_indexed,
                      u32 index_offset, VideoCore::Perf::ProfLap& prof);

    void LogDrawTrace(const char* kind, const void* pipeline, const Shader::Info* cs_info = nullptr);
    void DumpBoundImages();
    void DumpAllBoundImages();
    void TraceGdsAfter(u64 pgm_hash);
    void DumpBuffers();
    u32 trace_clear_mask{}; ///< bit cb = colour attachment cleared, bit 8 depth, bit 9 stencil (trace)
    u32 trace_mrt_mask{};   ///< colour slots written by the current graphics pipeline (trace)
    void ResetBindings(bool is_compute);
    u64 last_dispatch_hash{}; ///< nhlport: shader hash of the dispatch being bound

    bool IsComputeMetaClear(const Pipeline* pipeline);
    bool IsComputeImageCopy(const Pipeline* pipeline);
    bool IsComputeImageClear(const Pipeline* pipeline);

private:
    friend class VideoCore::BufferCache;

    const Instance& instance;
    Scheduler& scheduler;
    Runtime& runtime;
    VideoCore::PageManager page_manager;
    VideoCore::BufferCache buffer_cache;
    VideoCore::TextureCache texture_cache;
    AmdGpu::Liverpool* liverpool;
    Core::MemoryManager* memory;
    boost::icl::interval_set<VAddr> mapped_ranges;
    Common::SharedFirstMutex mapped_ranges_mutex;
    PipelineCache pipeline_cache;
    const bool host_markers_enabled;
    const bool guest_markers_enabled;

    struct ImageBinding {
        VideoCore::ImageId image_id;
        VideoCore::TextureCache::ImageDesc desc;
    };
    std::array<ImageBinding, Shader::NUM_IMAGES> image_bindings;
    std::array<ImageBinding, AmdGpu::NUM_COLOR_BUFFERS> cb_descs;
    ImageBinding db_desc;
    VideoCore::DescMemo desc_memo; ///< nhlport: finished descriptions (NHLPORT_DESC_MEMO)

    boost::container::static_vector<vk::DescriptorImageInfo, Shader::NUM_IMAGES> image_infos;
    boost::container::static_vector<vk::DescriptorBufferInfo, Shader::NUM_BUFFERS> buffer_infos;

    struct BoundBuffer {
        const VideoCore::Buffer* buffer;
        u64 offset;
        u32 size;
        vk::AccessFlags2 src_access;
    };
    std::vector<BoundBuffer> bound_buffers;
    std::vector<VideoCore::ImageId> bound_images;

    u32 set_write_index{};
    Pipeline::DescriptorWrites set_writes;
    Shader::PushData push_data;

    bool attachment_feedback_loop{};
    bool needs_barrier{};
    bool prof_in_draw{}; ///< nhlport draw profiler: BindResources called from Draw
    /// nhlport stage 14: per-pass draw counters (NHLPORT_PASS_STATS=1) and the skip list
    /// (NHLPORT_SKIP_PASS=WxH[,WxH...], depth buffer sizes as the registers give them).
    bool pass_stats{};
    u32 skip_pass_count{};
    std::array<u64, 8> skip_pass_sizes{}; ///< (w << 32) | h
    /// NHLPORT_SKIP_PASS_ALL=1 also drops the draws that carry the pass's depth clear (default
    /// keeps them so the skipped target still gets cleared instead of holding stale depth).
    bool skip_pass_all{};
    /// nhlport stage 14c (all default off):
    /// NHLPORT_SKIP_WARMUP=N: a skip-listed target is drawn normally in its first N GPU frames.
    u32 skip_warmup{};
    struct WarmTarget {
        u64 address;
        u32 extent;      ///< CbDbExtent raw (image size hint), tells dyn-res images apart
        u32 drawn_frames;
        u64 last_frame;
    };
    std::array<WarmTarget, 64> warm_targets{};
    u32 warm_count{};
    bool warm_full_logged{};
    /// NHLPORT_PASS_DRAWSTATS=WxH: per-draw stats (shaders, index counts) for depth-only passes
    /// with this depth register size -> nhl24_passdraws.csv.
    u64 drawstats_size{}; ///< (w << 32) | h
    /// NHLPORT_PASS_TIMERS=1 (needs NHLPORT_PASS_STATS=1): GPU-thread time per pass kind.
    bool pass_timers{};
    bool draw_thread{}; // nhlport: NHLPORT_DRAW_THREAD=1
    bool pass_noted{}; ///< BeginRendering reported this draw's pass kind (timer attribution)
    /// NHLPORT_SKIP_CPASS=WxH[,WxH...]: colour pass sizes to drop.
    u32 skip_cpass_count{};
    std::array<u64, 8> skip_cpass_sizes{}; ///< (w << 32) | h
    /// nhlport stage 15: pass inspector state (null = off) and whether toggle rules are live.
    std::unique_ptr<PassInspect::State> inspect;
    bool inspect_rules{};
};

} // namespace Vulkan
