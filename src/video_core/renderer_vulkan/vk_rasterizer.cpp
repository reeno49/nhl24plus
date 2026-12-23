// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/diag_log.h"
#include "common/debug.h"
#include "common/path_util.h"
#include "common/io_file.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "core/memory.h"
#include "shader_recompiler/resource.h"
#include "shader_recompiler/runtime_info.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include <chrono>
#include <cstdlib>
#include <thread>
#include "video_core/perf_counters.h"
#include "video_core/draw_census.h" // nhlport stage 12a
#include "video_core/upload_prof.h" // nhlport stage 16a
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/pass_inspector.h" // nhlport stage 15
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_hle.h"
#include "video_core/texture_cache/image_view.h"
#include "video_core/texture_cache/texture_cache.h"
#include "common/scope_exit.h"
#include <cstring>
#include <filesystem>
#include <fstream>
#include <type_traits>
#include <xxhash.h>

namespace Vulkan {

// nhlport stage 14c: steady clock in ns for the per-pass timers.
static u64 PassNowNs() {
    return u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
                   .count());
}

// nhlport stage 14c: parses "WxH[,WxH...]" into (w << 32) | h keys; returns the cleaned list.
static std::string ParseSizeList(const char* v, std::array<u64, 8>& sizes, u32& count) {
    std::string list;
    count = 0;
    if (!v || !*v || *v == '0') {
        return list;
    }
    const char* p = v;
    while (*p && count < sizes.size()) {
        char* end = nullptr;
        const unsigned long w = std::strtoul(p, &end, 10);
        if (end == p || (*end != 'x' && *end != 'X')) {
            break;
        }
        p = end + 1;
        const unsigned long h = std::strtoul(p, &end, 10);
        if (end == p) {
            break;
        }
        p = end;
        if (w > 0 && h > 0 && w <= 16384 && h <= 16384) {
            sizes[count++] = (u64(w) << 32) | u64(h);
            list += fmt::format("{}{}x{}", list.empty() ? "" : ",", w, h);
        }
        while (*p == ',' || *p == ';' || *p == ' ') {
            ++p;
        }
    }
    return list;
}

static Shader::PushData MakeUserData(const AmdGpu::Regs& regs) {
    // TODO(roamic): Add support for multiple viewports and geometry shaders when ViewportIndex
    // is encountered and implemented in the recompiler.
    Shader::PushData push_data{};
    push_data.xoffset = regs.viewport_control.xoffset_enable ? regs.viewports[0].xoffset : 0.f;
    push_data.xscale = regs.viewport_control.xscale_enable ? regs.viewports[0].xscale : 1.f;
    push_data.yoffset = regs.viewport_control.yoffset_enable ? regs.viewports[0].yoffset : 0.f;
    push_data.yscale = regs.viewport_control.yscale_enable ? regs.viewports[0].yscale : 1.f;
    return push_data;
}

Rasterizer::Rasterizer(const Instance& instance_, Scheduler& scheduler_, Runtime& runtime_,
                       AmdGpu::Liverpool* liverpool_)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_}, page_manager{this},
      buffer_cache{instance, scheduler, runtime, liverpool_, texture_cache, page_manager},
      texture_cache{instance, scheduler, runtime, liverpool_, buffer_cache, page_manager},
      liverpool{liverpool_}, memory{Core::Memory::Instance()},
      pipeline_cache{instance, scheduler, liverpool, buffer_cache.GetSparsePageShift()},
      host_markers_enabled{EmulatorSettings.IsVkHostMarkersEnabled()},
      guest_markers_enabled{EmulatorSettings.IsVkGuestMarkersEnabled()} {
    if (!EmulatorSettings.IsNullGPU()) {
        liverpool->BindRasterizer(this);
    }
    Diag::SetSessionInfo("draw profiler (NHLPORT_DRAW_PROF)",
                         VideoCore::Perf::prof_on ? "on" : "off");
    Diag::SetSessionInfo("draw profiler sub-timers (NHLPORT_DRAW_PROF_SUB)",
                         VideoCore::Perf::prof_sub_on ? "on" : "off");
    // nhlport stage 16a: what gets uploaded and why (measurement only).
    Diag::SetSessionInfo("upload profiler (NHLPORT_UPLOAD_PROF)",
                         VideoCore::UploadProf::on ? "on" : "off");
    if (VideoCore::UploadProf::on) {
        VideoCore::UploadProf::SetDirectory(
            Common::FS::GetUserPath(Common::FS::PathType::LogDir));
    }
    // nhlport stage 16b: new colour/depth targets are cleared instead of filled from old memory.
    const u32 skip_fill = VideoCore::SkipTargetFillMode();
    Diag::SetSessionInfo("skip first fill of new targets (NHLPORT_SKIP_TARGET_FILL)",
                         skip_fill == 0   ? "off"
                         : skip_fill == 1 ? "1 (game memory only)"
                                          : "2 (game memory + gpu buffers)");
    // nhlport draw thread: direct draws are recorded into the command buffer on a second thread.
    if (const char* v = std::getenv("NHLPORT_DRAW_THREAD"); v && std::string_view{v} == "1") {
        draw_thread = true;
        scheduler.EnableDrawThread();
    }
    Diag::SetSessionInfo("draw recorder thread (NHLPORT_DRAW_THREAD)", draw_thread ? "on" : "off");
    Diag::SetSessionInfo("pipeline last-key memo (NHLPORT_PIPE_MEMO)",
                         VideoCore::Perf::pipe_memo_on ? "on" : "off");
    Diag::SetSessionInfo("pipeline sub-timers (NHLPORT_PIPE_PROF)",
                         VideoCore::Perf::pipe_prof_on ? "on" : "off");
    Diag::SetSessionInfo("buffer sub-timers (NHLPORT_BUF_PROF)",
                         VideoCore::Perf::buf_prof_on && VideoCore::Perf::prof_on ? "on" : "off");
    Diag::SetSessionInfo("texel sync memo (NHLPORT_SYNC_MEMO)",
                         VideoCore::Perf::sync_memo_mode == 2   ? "verify"
                         : VideoCore::Perf::sync_memo_mode == 1 ? "on"
                                                                : "off");
    Diag::SetSessionInfo("spec input memo (NHLPORT_SPEC_MEMO)",
                         VideoCore::Perf::spec_memo_on ? "on" : "off");
    Diag::SetSessionInfo("permutation probe (NHLPORT_SPEC_FAST)",
                         VideoCore::Perf::spec_fast_mode == 2   ? "verify"
                         : VideoCore::Perf::spec_fast_mode == 1 ? "on"
                                                                : "off");
    // nhlport stage 14a/14b: per-pass draw counters and the depth-only pass skip list.
    {
        const char* v = std::getenv("NHLPORT_PASS_STATS");
        pass_stats = v && *v && *v != '0';
        Diag::SetSessionInfo("per-pass draw counters (NHLPORT_PASS_STATS)",
                             pass_stats ? "on (nhl24_passes.csv)" : "off");
    }
    {
        std::string list;
        // Safe default skip list (tested clean); NHLPORT_SKIP_PASS=0 turns skipping off.
        const char* skip_env = std::getenv("NHLPORT_SKIP_PASS");
        if (!skip_env || !*skip_env) {
            skip_env = "2048x1024,2304x2176";
        }
        if (const char* v = skip_env; v && *v && *v != '0') {
            const char* p = v;
            while (*p && skip_pass_count < skip_pass_sizes.size()) {
                char* end = nullptr;
                const unsigned long w = std::strtoul(p, &end, 10);
                if (end == p || (*end != 'x' && *end != 'X')) {
                    break;
                }
                p = end + 1;
                const unsigned long h = std::strtoul(p, &end, 10);
                if (end == p) {
                    break;
                }
                p = end;
                if (w > 0 && h > 0 && w <= 16384 && h <= 16384) {
                    skip_pass_sizes[skip_pass_count++] = (u64(w) << 32) | u64(h);
                    list += fmt::format("{}{}x{}", list.empty() ? "" : ",", w, h);
                }
                while (*p == ',' || *p == ';' || *p == ' ') {
                    ++p;
                }
            }
        }
        const char* all = std::getenv("NHLPORT_SKIP_PASS_ALL");
        skip_pass_all = all && *all && *all != '0';
        Diag::SetSessionInfo(
            "depth-only pass skip (NHLPORT_SKIP_PASS)",
            skip_pass_count ? fmt::format("on: {} ({})", list,
                                          skip_pass_all ? "all draws dropped"
                                                        : "clearing draws kept")
                            : std::string{"off"});
    }
    // nhlport stage 14c (all default off): warm-up before skipping, per-draw stats for one depth
    // pass size, per-pass GPU-thread timers, colour pass skip.
    {
        if (const char* v = std::getenv("NHLPORT_SKIP_WARMUP"); v && *v && *v != '0') {
            char* end = nullptr;
            const unsigned long n = std::strtoul(v, &end, 10);
            skip_warmup = (end != v && n > 0) ? u32(std::min<unsigned long>(n, 100000)) : 120u;
        }
        Diag::SetSessionInfo(
            "skip warm-up (NHLPORT_SKIP_WARMUP)",
            skip_warmup ? fmt::format("on: each new skip-listed target drawn normally for its "
                                      "first {} GPU frames",
                                      skip_warmup)
                        : std::string{"off"});
    }
    {
        std::array<u64, 8> one{};
        u32 n = 0;
        const std::string list = ParseSizeList(std::getenv("NHLPORT_PASS_DRAWSTATS"), one, n);
        drawstats_size = n ? one[0] : 0;
        Diag::SetSessionInfo("per-draw stats for one depth-only pass (NHLPORT_PASS_DRAWSTATS)",
                             n ? fmt::format("on: {} (nhl24_passdraws.csv)",
                                             list.substr(0, list.find(',')))
                               : std::string{"off"});
    }
    {
        const char* v = std::getenv("NHLPORT_PASS_TIMERS");
        const bool want = v && *v && *v != '0';
        pass_timers = want && pass_stats;
        Diag::SetSessionInfo("per-pass GPU-thread timers (NHLPORT_PASS_TIMERS)",
                             pass_timers ? "on (kind_us / unattr_us columns in nhl24_passes.csv)"
                             : want      ? "off (needs NHLPORT_PASS_STATS=1)"
                                         : "off");
    }
    {
        const std::string list =
            ParseSizeList(std::getenv("NHLPORT_SKIP_CPASS"), skip_cpass_sizes, skip_cpass_count);
        Diag::SetSessionInfo("colour pass skip (NHLPORT_SKIP_CPASS)",
                             skip_cpass_count
                                 ? fmt::format("on: {} (clearing draws kept)", list)
                                 : std::string{"off"});
    }
    // nhlport stage 15: pass inspector (default off).
    if (const char* v = std::getenv("NHLPORT_PASS_INSPECT"); v && *v && *v != '0') {
        inspect = std::make_unique<PassInspect::State>();
        auto& st = *inspect;
        if (const char* g = std::getenv("NHLPORT_PASS_GRAPH_SECS"); g && *g) {
            const unsigned long n = std::strtoul(g, nullptr, 10);
            st.graph_secs = u32(std::clamp<unsigned long>(n, 1, 3600));
        }
        const auto user = Common::FS::GetUserPath(Common::FS::PathType::UserDir);
        st.log_dir = Common::FS::GetUserPath(Common::FS::PathType::LogDir);
        st.toggles_path = user / "pass_toggles.txt";
        st.trigger_path = user / "dump_frame.txt";
        std::error_code ec;
        if (!std::filesystem::exists(st.toggles_path, ec)) {
            Common::FS::IOFile file(st.toggles_path, Common::FS::FileAccessMode::Create);
            if (file.IsOpen()) {
                file.WriteSpan(std::span<const char>{PassInspect::kToggleTemplate.data(),
                                                     PassInspect::kToggleTemplate.size()});
            }
        }
        st.graph = std::fopen((st.log_dir / "nhl24_passgraph.csv").string().c_str(), "wb");
        if (st.graph) {
            std::fputs("frame,pass,kind,label,w,h,reg_w,reg_h,colour,depth,draws,skipped,vs,ps,"
                       "targets,reads,static_reads,read_by,unread,rule\n",
                       st.graph);
        }
        const auto now = std::chrono::steady_clock::now();
        st.next_sample = now + std::chrono::seconds(5);
        st.next_check = now;
        st.next_status = now + std::chrono::seconds(10);
        InspectCheckFiles(true);
    }
    Diag::SetSessionInfo(
        "pass inspector (NHLPORT_PASS_INSPECT)",
        inspect ? fmt::format("on: one frame every {} s -> nhl24_passgraph.csv + nhl24_passcat.csv; "
                              "toggles {}; frame dump = F1 or dump_frame.txt",
                              inspect->graph_secs, inspect->toggles_path.string())
                : std::string{"off"});
    memory->SetRasterizer(this);

    scheduler.SetSubmitCallback([this](Vulkan::SubmitInfo& info) {
        runtime.FlushBarriers();
        buffer_cache.SubmitPendingArenaBinds(info);
    });
}

Rasterizer::~Rasterizer() {
    if (inspect && inspect->graph) { // nhlport stage 15
        std::fclose(inspect->graph);
        inspect->graph = nullptr;
    }
}

// nhlport stage 14: decided from the registers alone (before the pipeline lookup), so a skipped
// draw costs almost nothing. A colour buffer counts as written when it has an address + format
// and both its target mask and the pixel shader's export mask are non-zero.
bool Rasterizer::RegsDepthOnly(u32& reg_w, u32& reg_h) const {
    const auto& regs = liverpool->regs;
    if (!regs.depth_control.depth_enable || !regs.depth_buffer.DepthValid()) {
        return false;
    }
    if (regs.color_control.mode != AmdGpu::ColorControl::OperationMode::Disable) {
        for (u32 cb = 0; cb < AmdGpu::NUM_COLOR_BUFFERS; ++cb) {
            if (regs.color_buffers[cb] && regs.color_target_mask.GetMask(cb) != 0 &&
                regs.color_shader_mask.GetMask(cb) != 0) {
                return false;
            }
        }
    }
    reg_w = regs.depth_buffer.Pitch();
    reg_h = regs.depth_buffer.Height();
    return true;
}

bool Rasterizer::SkipPassDraw(u32 w, u32 h) {
    const u64 key = (u64(w) << 32) | h;
    bool listed = false;
    for (u32 i = 0; i < skip_pass_count; ++i) {
        listed |= skip_pass_sizes[i] == key;
    }
    if (!listed) {
        return false;
    }
    const auto& regs = liverpool->regs;
    if (!skip_pass_all) {
        // Keep the draw that carries the pass's depth clear (register clear or a pending HTILE
        // fast clear), so the target ends up cleared rather than holding last frame's depth.
        const bool reg_clear = regs.depth_render_control.depth_clear_enable &&
                               regs.depth_control.depth_write_enable;
        const bool meta_clear = texture_cache.IsMetaCleared(
            regs.depth_htile_data_base.GetAddress(), regs.depth_view.slice_start);
        if (reg_clear || meta_clear) {
            Diag::NotePassSkip(w, h, false);
            return false;
        }
    }
    // nhlport stage 14c: a target (dyn-res gives one depth image per size) is drawn normally
    // for its first skip_warmup frames before its draws are dropped.
    if (skip_warmup && WarmingUp(regs.depth_buffer.DepthAddress(), liverpool->last_db_extent.raw,
                                 w, h, false)) {
        return false;
    }
    Diag::NotePassSkip(w, h, true);
    return true;
}

// nhlport stage 14c: decided from the registers before the pipeline lookup, like SkipPassDraw.
// A colour target counts as written when it has an address + format and both its target mask
// and the pixel shader's export mask are non-zero. Every written target must have a listed size
// (register Pitch x Height or the CB extent hint, which is the image size the cache uses).
bool Rasterizer::SkipColourPassDraw() {
    const auto& regs = liverpool->regs;
    if (regs.color_control.mode != AmdGpu::ColorControl::OperationMode::Normal) {
        return false;
    }
    s32 first = -1;
    u32 fw = 0, fh = 0;
    for (u32 cb = 0; cb < AmdGpu::NUM_COLOR_BUFFERS; ++cb) {
        const auto& col = regs.color_buffers[cb];
        if (!col || regs.color_target_mask.GetMask(cb) == 0 ||
            regs.color_shader_mask.GetMask(cb) == 0) {
            continue;
        }
        const auto& hint = liverpool->last_cb_extent[cb];
        const u64 reg_key = (u64(col.Pitch()) << 32) | col.Height();
        const u64 hint_key = hint.Valid() ? (u64(hint.width) << 32) | hint.height : 0;
        bool listed = false;
        for (u32 i = 0; i < skip_cpass_count; ++i) {
            listed |= skip_cpass_sizes[i] == reg_key || (hint_key && skip_cpass_sizes[i] == hint_key);
        }
        if (!listed) {
            return false;
        }
        const u32 w = hint.Valid() ? hint.width : col.Pitch();
        const u32 h = hint.Valid() ? hint.height : col.Height();
        if (texture_cache.IsMetaCleared(col.CmaskAddress(), col.BaseSlice())) {
            Diag::NoteColourSkip(w, h, false); // keep: carries the target's fast clear
            return false;
        }
        if (first < 0) {
            first = s32(cb);
            fw = w;
            fh = h;
        }
    }
    if (first < 0) {
        return false;
    }
    const bool depth_bound = (regs.depth_control.depth_enable && regs.depth_buffer.DepthValid()) ||
                             (regs.depth_control.stencil_enable && regs.depth_buffer.StencilValid());
    if (depth_bound) {
        const bool reg_clear = (regs.depth_render_control.depth_clear_enable &&
                                regs.depth_control.depth_write_enable) ||
                               regs.depth_render_control.stencil_clear_enable;
        const bool meta_clear = texture_cache.IsMetaCleared(
            regs.depth_htile_data_base.GetAddress(), regs.depth_view.slice_start);
        if (reg_clear || meta_clear) {
            Diag::NoteColourSkip(fw, fh, false); // keep: carries the depth/stencil clear
            return false;
        }
    }
    if (skip_warmup && WarmingUp(regs.color_buffers[first].Address(),
                                 liverpool->last_cb_extent[first].raw, fw, fh, true)) {
        return false;
    }
    Diag::NoteColourSkip(fw, fh, true);
    return true;
}

bool Rasterizer::WarmingUp(u64 address, u32 extent, u32 reg_w, u32 reg_h, bool colour) {
    const u64 frame = VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed);
    const u32 ew = extent & 0xffffu, eh = extent >> 16; // CbDbExtent: width low, height high
    WarmTarget* t = nullptr;
    for (u32 i = 0; i < warm_count; ++i) {
        if (warm_targets[i].address == address && warm_targets[i].extent == extent) {
            t = &warm_targets[i];
            break;
        }
    }
    if (!t) {
        if (warm_count == warm_targets.size()) {
            if (!warm_full_logged) {
                warm_full_logged = true;
                Diag::Event("pass-warm", "warm-up table full (64 targets): later new targets "
                                         "are skipped without warm-up");
            }
            return false;
        }
        t = &warm_targets[warm_count++];
        *t = {address, extent, 0, ~u64{0}};
        Diag::NoteWarmTarget(address, ew, eh, reg_w, reg_h, colour, false);
    }
    if (t->last_frame != frame && t->drawn_frames <= skip_warmup) {
        t->last_frame = frame;
        if (++t->drawn_frames == skip_warmup + 1) {
            Diag::NoteWarmTarget(address, ew, eh, reg_w, reg_h, colour, true);
        }
    }
    if (t->drawn_frames <= skip_warmup) {
        Diag::NotePassWarm(colour);
        return true;
    }
    return false;
}

bool Rasterizer::PassGate(bool is_indexed, bool indirect) {
    u32 w = 0, h = 0;
    const bool depth_only = RegsDepthOnly(w, h);
    bool skip = false;
    if (depth_only) {
        if (skip_pass_count) {
            skip = SkipPassDraw(w, h);
        }
    } else if (skip_cpass_count) {
        skip = SkipColourPassDraw();
    }
    if (!skip && inspect_rules) { // nhlport stage 15: live toggle-file rules
        skip = InspectRuleSkip(depth_only, w, h);
    }
    if (skip && inspect) {
        if (inspect->open && !inspect->cur.empty()) {
            ++inspect->cur.back().skipped;
        } else {
            ++inspect->pending_skipped;
        }
    }
    if (drawstats_size && depth_only && ((u64(w) << 32) | h) == drawstats_size) {
        const auto& regs = liverpool->regs;
        Diag::NotePassDrawDetail(regs.vs_program.Address<u64>(), regs.ps_program.Address<u64>(),
                                 indirect ? 0u : regs.num_indices, is_indexed, indirect, skip);
    }
    return skip;
}

bool Rasterizer::FilterDraw() {
    const auto& regs = liverpool->regs;
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::EliminateFastClear) {
        // Clears the render target if FCE is launched before any draws
        EliminateFastClear();
        return false;
    }
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::FmaskDecompress) {
        // TODO: check for a valid MRT1 to promote the draw to the resolve pass.
        LOG_TRACE(Render_Vulkan, "FMask decompression pass skipped");
        ScopedMarkerInsert("FmaskDecompress");
        EliminateFastClear();
        return false;
    }
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Resolve) {
        LOG_TRACE(Render_Vulkan, "Resolve pass");
        Resolve();
        return false;
    }
    if (regs.primitive_type == AmdGpu::PrimitiveType::None) {
        LOG_TRACE(Render_Vulkan, "Primitive type 'None' skipped");
        ScopedMarkerInsert("PrimitiveTypeNone");
        return false;
    }

    const bool cb_disabled =
        regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable;
    const auto depth_copy =
        regs.depth_render_override.force_z_dirty && regs.depth_render_override.force_z_valid &&
        regs.depth_buffer.DepthValid() && regs.depth_buffer.DepthWriteValid() &&
        regs.depth_buffer.DepthAddress() != regs.depth_buffer.DepthWriteAddress();
    const auto stencil_copy =
        regs.depth_render_override.force_stencil_dirty &&
        regs.depth_render_override.force_stencil_valid && regs.depth_buffer.StencilValid() &&
        regs.depth_buffer.StencilWriteValid() &&
        regs.depth_buffer.StencilAddress() != regs.depth_buffer.StencilWriteAddress();
    if (cb_disabled && (depth_copy || stencil_copy)) {
        // Games may disable color buffer and enable force depth/stencil dirty and valid to
        // do a copy from one depth-stencil surface to another, without a pixel shader.
        // We need to detect this case and perform the copy, otherwise it will have no effect.
        LOG_TRACE(Render_Vulkan, "Performing depth-stencil override copy");
        DepthStencilCopy(depth_copy, stencil_copy);
        return false;
    }

    return true;
}

void Rasterizer::PrepareRenderState(const GraphicsPipeline* pipeline) {
    // Prefetch render targets to handle overlaps with bound textures (e.g. mipgen)
    const auto& key = pipeline->GetGraphicsKey();
    const auto& regs = liverpool->regs;
    if (regs.color_control.degamma_enable) {
        LOG_WARNING(Render_Vulkan, "Color buffers require gamma correction");
    }

    const bool skip_cb_binding =
        regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable;
    for (s32 cb = 0; cb < std::bit_width(key.mrt_mask); ++cb) {
        auto& [image_id, desc] = cb_descs[cb];
        const auto& col_buf = regs.color_buffers[cb];
        const u32 target_mask = regs.color_target_mask.GetMask(cb);
        if (skip_cb_binding || !col_buf || !target_mask || (key.mrt_mask & (1 << cb)) == 0) {
            image_id = {};
            continue;
        }
        const auto& hint = liverpool->last_cb_extent[cb];
        const u64 t0 = VideoCore::Perf::ProfT(prof_in_draw && VideoCore::Perf::prof_on);
        desc_memo.Color(&desc, cb, col_buf, hint);
        image_id = texture_cache.FindImage(desc);
        VideoCore::Perf::ProfSubAdd(prof_in_draw && VideoCore::Perf::prof_on,
                                    VideoCore::Perf::SubTgtFind, t0);
        bound_images.emplace_back(image_id);
        auto& image = texture_cache.GetImage(image_id);
        image.binding.is_target = 1u;
    }

    if ((regs.depth_control.depth_enable && regs.depth_buffer.DepthValid()) ||
        (regs.depth_control.stencil_enable && regs.depth_buffer.StencilValid())) {
        const auto htile_address = regs.depth_htile_data_base.GetAddress();
        const auto& hint = liverpool->last_db_extent;
        auto& [image_id, desc] = db_desc;
        const u64 t0 = VideoCore::Perf::ProfT(prof_in_draw && VideoCore::Perf::prof_on);
        desc_memo.Depth(&desc, regs.depth_buffer, regs.depth_view, regs.depth_control,
                        htile_address, hint);
        image_id = texture_cache.FindImage(desc);
        VideoCore::Perf::ProfSubAdd(prof_in_draw && VideoCore::Perf::prof_on,
                                    VideoCore::Perf::SubTgtFind, t0);
        bound_images.emplace_back(image_id);
        auto& image = texture_cache.GetImage(image_id);
        image.binding.is_target = 1u;
    } else {
        db_desc.image_id = {};
    }
}

static std::pair<u32, u32> GetDrawOffsets(const AmdGpu::Regs& regs, const Shader::Info& info,
                                          const Shader::Gcn::FetchShaderData& fetch_shader) {
    u32 vertex_offset = regs.index_offset;
    u32 instance_offset = 0;
    if (!fetch_shader.Empty()) {
        if (vertex_offset == 0 && fetch_shader.vertex_offset_sgpr != -1) {
            vertex_offset = info.user_data[fetch_shader.vertex_offset_sgpr];
        }
        if (fetch_shader.instance_offset_sgpr != -1) {
            instance_offset = info.user_data[fetch_shader.instance_offset_sgpr];
        }
    }
    return {vertex_offset, instance_offset};
}

void Rasterizer::EliminateFastClear() {
    auto& col_buf = liverpool->regs.color_buffers[0];
    if (!col_buf || !col_buf.info.fast_clear) {
        return;
    }
    VideoCore::TextureCache::ImageDesc desc(col_buf, liverpool->last_cb_extent[0]);
    const auto image_id = texture_cache.FindImage(desc);
    const auto& image_view = texture_cache.FindRenderTarget(image_id, desc);
    if (!texture_cache.IsMetaCleared(col_buf.CmaskAddress(), col_buf.view.slice_start)) {
        return;
    }
    for (u32 slice = col_buf.view.slice_start; slice <= col_buf.view.slice_max; ++slice) {
        texture_cache.TouchMeta(col_buf.CmaskAddress(), slice, false);
    }
    auto& image = texture_cache.GetImage(image_id);
    const auto clear_value = ColorClearValue(col_buf);

    ScopeMarkerBegin(fmt::format("EliminateFastClear:MRT={:#x}:M={:#x}", col_buf.Address(),
                                 col_buf.CmaskAddress()));
    runtime.ClearImage(&image, desc.view_info.range, clear_value);
    ScopeMarkerEnd();
}

vk::ClearValue Rasterizer::ColorClearValue(const AmdGpu::ColorBuffer& col_buf) const {
    auto clear_value = LiverpoolToVK::ColorBufferClearValue(col_buf);
    const VAddr cmask = col_buf.CmaskAddress();
    if (texture_cache.IsMetaShaderRead(cmask)) {
        // NHL 24 derives its UI coverage mask from the CMASK of the UI target (see
        // TextureCache::MarkMetaShaderRead). Its fast clear is transparent black already, the
        // black band under the HUD is drawn by the game itself (2026-10-12), so the clear value
        // is left as the registers say. NHLPORT_CLEAR_DEBUG=1 paints such clears red so the
        // never-drawn area of the target is visible in image dumps and screenshots.
        static const bool clear_debug = [] {
            const char* v = std::getenv("NHLPORT_CLEAR_DEBUG");
            return v && v[0] == '1';
        }();
        if (clear_debug) {
            clear_value.color.float32[0] = 1.0f;
            clear_value.color.float32[3] = 0.0f;
        }
        if (VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
            VideoCore::Perf::DrawLog(fmt::format(
                "meta-clear-shader-read f{} @ {:#x} target {:#x} clear {:#x}", VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed),
                cmask, col_buf.Address(), col_buf.clear_word0));
        }
    }
    return clear_value;
}

// nhlport stage 12a: draw census signature (pipeline, programs, user data, resource table, draw
// size, index buffer, render targets, scissor/viewport). Only built with NHLPORT_CENSUS=1.
template <typename Regs>
static u64 CensusGfxSig(const GraphicsPipeline* pipeline, const Regs& regs, bool is_indexed,
                        u32 index_offset) {
    auto& buf = VideoCore::Census::gpu.buf;
    buf.clear();
    const auto push64 = [&](u64 v) {
        buf.push_back(u32(v));
        buf.push_back(u32(v >> 32));
    };
    push64(reinterpret_cast<uintptr_t>(pipeline));
    for (const auto* st : pipeline->GetStages()) {
        if (!st) {
            buf.push_back(0);
            continue;
        }
        push64(st->pgm_hash);
        buf.insert(buf.end(), st->user_data.begin(), st->user_data.end());
        buf.insert(buf.end(), st->flattened_ud_buf.begin(), st->flattened_ud_buf.end());
    }
    buf.push_back(regs.num_indices);
    buf.push_back(regs.num_instances.NumInstances());
    buf.push_back(is_indexed ? 1u : 0u);
    buf.push_back(index_offset);
    push64(u64(regs.index_base_address.template Address<VAddr>()));
    for (u32 cb = 0; cb < AmdGpu::NUM_COLOR_BUFFERS; ++cb) {
        push64(u64(regs.color_buffers[cb].Address()));
    }
    push64(u64(regs.depth_buffer.DepthAddress()));
    buf.push_back(u32(regs.screen_scissor.top_left_x));
    buf.push_back(u32(regs.screen_scissor.top_left_y));
    buf.push_back(u32(regs.screen_scissor.bottom_right_x));
    buf.push_back(u32(regs.screen_scissor.bottom_right_y));
    const auto& vp = regs.viewports[0];
    buf.push_back(std::bit_cast<u32>(vp.xscale));
    buf.push_back(std::bit_cast<u32>(vp.yscale));
    buf.push_back(std::bit_cast<u32>(vp.xoffset));
    buf.push_back(std::bit_cast<u32>(vp.yoffset));
    return XXH3_64bits(buf.data(), buf.size() * sizeof(u32));
}

void Rasterizer::Draw(bool is_indexed, u32 index_offset) {
    RENDERER_TRACE;
    // nhlport stage 14c: this draw's GPU-thread time, credited to its pass kind.
    pass_noted = false;
    const u64 pass_t0 = pass_timers ? PassNowNs() : 0;
    SCOPE_EXIT {
        if (pass_timers) {
            Diag::NotePassTime(PassNowNs() - pass_t0, pass_noted);
            pass_noted = false;
        }
    };
    VideoCore::Census::Scope census; // nhlport stage 12a (no-op unless NHLPORT_CENSUS=1)
    namespace P = VideoCore::Perf;
    P::ProfLap prof; // nhlport draw-phase profiler
    if (P::prof_on) {
        P::ProfAdd(P::prof_draws, 1);
        if ((P::prof_draws.load(std::memory_order_relaxed) & 63) == 0) {
            Diag::SampleGpuCore(); // which CPU core the GPU thread is on (1 in 64 draws)
        }
    }

    scheduler.PopPendingOperations();
    prof.Lap(P::ProfPop);

    VideoCore::Perf::draws.fetch_add(1, std::memory_order_relaxed);
    if (!FilterDraw()) {
        prof.Lap(P::ProfFilter);
        return;
    }
    prof.Lap(P::ProfFilter);
    if ((skip_pass_count || skip_cpass_count || drawstats_size || inspect_rules) &&
        PassGate(is_indexed, false)) { // nhlport stage 14b/14c/15
        return;
    }

    const auto& regs = liverpool->regs;
    const GraphicsPipeline* pipeline = pipeline_cache.GetGraphicsPipeline();
    prof.Lap(P::ProfPipeline);
    if (!pipeline) {
        VideoCore::Perf::draw_skip_pipeline.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    PrepareRenderState(pipeline);
    if (inspect) { // nhlport stage 15: pass tracking (may dump the previous pass)
        InspectBeginDraw(pipeline);
    }
    prof.Lap(P::ProfTargets);
    prof_in_draw = true; // BindResources splits its time into buffers / textures / dma
    const bool bound = BindResources(pipeline);
    prof_in_draw = false;
    prof.Restart();
    if (!bound) {
        VideoCore::Perf::draw_skip_bind.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (VideoCore::Census::on) { // nhlport stage 12a
        const auto stages = pipeline->GetStages();
        const auto* vs = stages[u32(Shader::SwStage::Vertex)];
        const auto* ps = stages[u32(Shader::SwStage::Fragment)];
        census.Arm(false, vs ? vs->pgm_hash : 0, ps ? ps->pgm_hash : 0,
                   CensusGfxSig(pipeline, regs, is_indexed, index_offset));
    }
    const auto state = BeginRendering(pipeline);
    prof.Lap(P::ProfBegin);

    if (draw_thread) {
        DrawRecorded(pipeline, state, is_indexed, index_offset, prof);
        return;
    }

    BindVertexBuffers(pipeline);
    if (is_indexed) {
        BindIndexBuffer(index_offset);
    }
    prof.Lap(P::ProfVertex);

    if (needs_barrier) {
        runtime.FlushBarriers();
    }
    prof.Lap(P::ProfBarrier);

    pipeline->BindResources(set_writes, push_data);
    prof.Lap(P::ProfDesc);
    UpdateDynamicState(pipeline, is_indexed);
    prof.Lap(P::ProfDynamic);
    scheduler.BeginRendering(state);
    prof.Lap(P::ProfRenderPass);

    const auto& vs_info = pipeline->GetStage(Shader::SwStage::Vertex);
    const auto& fetch_shader = pipeline->GetFetchShader();
    const auto [vertex_offset, instance_offset] = GetDrawOffsets(regs, vs_info, fetch_shader);

    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, pipeline->Handle());

    if (is_indexed) {
        cmdbuf.drawIndexed(regs.num_indices, regs.num_instances.NumInstances(), 0,
                           s32(vertex_offset), instance_offset);
    } else {
        cmdbuf.draw(regs.num_indices, regs.num_instances.NumInstances(), vertex_offset,
                    instance_offset);
    }
    DebugState.IncDrawCall();

    if (VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
        LogDrawTrace(is_indexed ? "drawi" : "draw", pipeline,
                     &pipeline->GetStage(Shader::SwStage::Fragment));
    }
    prof.Lap(P::ProfCmd);
    ResetBindings(false);
    prof.Lap(P::ProfReset);
}

// nhlport draw thread: the rest of Draw() with every Vulkan call copied into a RecordedDraw that
// the recorder thread replays. Lookups and state tracking stay here, in the same order.
void Rasterizer::DrawRecorded(const GraphicsPipeline* pipeline, const RenderState& state,
                              bool is_indexed, u32 index_offset, VideoCore::Perf::ProfLap& prof) {
    namespace P = VideoCore::Perf;
    const auto& regs = liverpool->regs;
    RecordedDraw& rec = scheduler.NextDraw();

    BindVertexBuffers(pipeline, &rec);
    rec.indexed = is_indexed;
    if (is_indexed) {
        BindIndexBuffer(index_offset, &rec);
    }
    prof.Lap(P::ProfVertex);

    if (needs_barrier) {
        runtime.FlushBarriers(); // records directly: waits for the queued draws first
    }
    prof.Lap(P::ProfBarrier);

    pipeline->FillDrawBinds(set_writes, push_data, rec);
    prof.Lap(P::ProfDesc);
    UpdateDynamicState(pipeline, is_indexed, &rec);
    prof.Lap(P::ProfDynamic);
    rec.render_state = state;
    rec.begin_rendering = scheduler.TrackBeginRendering(state, rec.end_rendering);
    prof.Lap(P::ProfRenderPass);

    const auto& vs_info = pipeline->GetStage(Shader::SwStage::Vertex);
    const auto& fetch_shader = pipeline->GetFetchShader();
    const auto [vertex_offset, instance_offset] = GetDrawOffsets(regs, vs_info, fetch_shader);
    rec.pipeline = pipeline->Handle();
    rec.count = regs.num_indices;
    rec.instance_count = regs.num_instances.NumInstances();
    rec.vertex_offset = s32(vertex_offset);
    rec.instance_offset = instance_offset;
    scheduler.SubmitDraw();
    DebugState.IncDrawCall();

    if (VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
        LogDrawTrace(is_indexed ? "drawi" : "draw", pipeline,
                     &pipeline->GetStage(Shader::SwStage::Fragment));
    }
    prof.Lap(P::ProfCmd);
    ResetBindings(false);
    prof.Lap(P::ProfReset);
}

void Rasterizer::DrawIndirect(bool is_indexed, VAddr arg_address, u32 offset, u32 stride,
                              u32 max_count, VAddr count_address, u16 vertex_sgpr_offset,
                              u16 instance_sgpr_offset) {
    RENDERER_TRACE;
    // nhlport stage 14c: this draw's GPU-thread time, credited to its pass kind.
    pass_noted = false;
    const u64 pass_t0 = pass_timers ? PassNowNs() : 0;
    SCOPE_EXIT {
        if (pass_timers) {
            Diag::NotePassTime(PassNowNs() - pass_t0, pass_noted);
            pass_noted = false;
        }
    };
    const VideoCore::Perf::ProfScope prof{VideoCore::Perf::ProfIndirect,
                                          VideoCore::Perf::prof_indirect};

    scheduler.PopPendingOperations();

    VideoCore::Perf::draws.fetch_add(1, std::memory_order_relaxed);
    if (!FilterDraw()) {
        return;
    }
    if ((skip_pass_count || skip_cpass_count || drawstats_size || inspect_rules) &&
        PassGate(is_indexed, true)) { // nhlport stage 14b/14c/15
        return;
    }

    const DrawIndirectParams params = {
        .vertex_sgpr_offset = vertex_sgpr_offset,
        .instance_sgpr_offset = instance_sgpr_offset,
    };
    const GraphicsPipeline* pipeline = pipeline_cache.GetGraphicsPipeline(params);
    if (!pipeline) {
        VideoCore::Perf::draw_skip_pipeline.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    PrepareRenderState(pipeline);
    if (inspect) { // nhlport stage 15
        InspectBeginDraw(pipeline);
    }
    if (!BindResources(pipeline)) {
        VideoCore::Perf::draw_skip_bind.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const auto state = BeginRendering(pipeline);

    BindVertexBuffers(pipeline);
    if (is_indexed) {
        BindIndexBuffer();
    }

    const auto size = stride * max_count;
    const auto [buffer, base] = buffer_cache.ObtainBuffer(arg_address + offset, size, false);
    needs_barrier |= runtime.IsBufferAccessed(buffer, base, size);
    bound_buffers.emplace_back(buffer, base, size, vk::AccessFlagBits2::eIndirectCommandRead);

    const VideoCore::Buffer* count_buffer;
    u64 count_offset;
    if (count_address != 0) {
        std::tie(count_buffer, count_offset) = buffer_cache.ObtainBuffer(count_address, 4, false);
        needs_barrier |= runtime.IsBufferAccessed(count_buffer, count_offset, 4);
        bound_buffers.emplace_back(count_buffer, count_offset, 4,
                                   vk::AccessFlagBits2::eIndirectCommandRead);
    }

    if (needs_barrier) {
        runtime.FlushBarriers();
    }

    pipeline->BindResources(set_writes, push_data);
    UpdateDynamicState(pipeline, is_indexed);
    scheduler.BeginRendering(state);

    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, pipeline->Handle());

    if (is_indexed) {
        ASSERT(sizeof(VkDrawIndexedIndirectCommand) == stride);

        if (count_address != 0) {
            cmdbuf.drawIndexedIndirectCount(buffer->Handle(), base, count_buffer->Handle(),
                                            count_offset, max_count, stride);
        } else {
            cmdbuf.drawIndexedIndirect(buffer->Handle(), base, max_count, stride);
        }
        DebugState.IncDrawCall();
    } else {
        ASSERT(sizeof(VkDrawIndirectCommand) == stride);

        if (count_address != 0) {
            cmdbuf.drawIndirectCount(buffer->Handle(), base, count_buffer->Handle(), count_offset,
                                     max_count, stride);
        } else {
            cmdbuf.drawIndirect(buffer->Handle(), base, max_count, stride);
        }
        DebugState.IncDrawCall();
    }

    if (VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
        LogDrawTrace("drawind", pipeline, &pipeline->GetStage(Shader::SwStage::Fragment));
    }
    ResetBindings(false);
}

void Rasterizer::DispatchDirect() {
    const VideoCore::Perf::ProfScope prof{VideoCore::Perf::ProfDispatch,
                                          VideoCore::Perf::prof_dispatch};
    VideoCore::Census::Scope census; // nhlport stage 12a (no-op unless NHLPORT_CENSUS=1)
    VideoCore::Perf::dispatches.fetch_add(1, std::memory_order_relaxed);
    RENDERER_TRACE;

    scheduler.PopPendingOperations();

    const auto& cs_program = liverpool->GetCsRegs();
    const ComputePipeline* pipeline = pipeline_cache.GetComputePipeline();
    if (!pipeline) {
        VideoCore::Perf::draw_skip_pipeline.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    const auto& cs = pipeline->GetStage(Shader::SwStage::Compute);
    last_dispatch_hash = cs.pgm_hash;
    if (ExecuteShaderHLE(cs, liverpool->regs, cs_program, *this)) {
        Diag::C::cs_hle.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    // A false result for a compute pipeline means an emulator fast path replaced the dispatch
    // (counted per kind in BindResources), so it is not a bind failure.
    if (!BindResources(pipeline)) {
        return;
    }
    if (VideoCore::Census::on) { // nhlport stage 12a: dispatch signature
        auto& buf = VideoCore::Census::gpu.buf;
        buf.clear();
        const u64 pp = reinterpret_cast<uintptr_t>(pipeline);
        buf.push_back(u32(pp));
        buf.push_back(u32(pp >> 32));
        buf.insert(buf.end(), cs.user_data.begin(), cs.user_data.end());
        buf.insert(buf.end(), cs.flattened_ud_buf.begin(), cs.flattened_ud_buf.end());
        buf.push_back(cs_program.dim_x);
        buf.push_back(cs_program.dim_y);
        buf.push_back(cs_program.dim_z);
        census.Arm(true, cs.pgm_hash, 0, XXH3_64bits(buf.data(), buf.size() * sizeof(u32)));
    }

    if (needs_barrier) {
        runtime.FlushBarriers();
    }

    scheduler.EndRendering();
    pipeline->BindResources(set_writes, push_data);

    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline->Handle());
    cmdbuf.dispatch(cs_program.dim_x, cs_program.dim_y, cs_program.dim_z);
    DebugState.IncDispatch();

    if (VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
        LogDrawTrace("disp", pipeline, &pipeline->GetStage(Shader::SwStage::Compute));
        TraceGdsAfter(pipeline->GetStage(Shader::SwStage::Compute).pgm_hash);
    }
    ResetBindings(true);
}

void Rasterizer::DispatchIndirect(VAddr address, u32 offset, u32 size) {
    const VideoCore::Perf::ProfScope prof{VideoCore::Perf::ProfDispatch,
                                          VideoCore::Perf::prof_dispatch};
    VideoCore::Perf::dispatches.fetch_add(1, std::memory_order_relaxed);
    RENDERER_TRACE;

    scheduler.PopPendingOperations();

    const auto& cs_program = liverpool->GetCsRegs();
    const ComputePipeline* pipeline = pipeline_cache.GetComputePipeline();
    if (!pipeline) {
        VideoCore::Perf::draw_skip_pipeline.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    if (!BindResources(pipeline)) {
        return;
    }

    if (VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
        // nhlport trace: where the indirect arguments come from (host copy = stream path)
        const bool gpu = buffer_cache.IsRegionGpuModified(address + offset, size);
        std::string vals;
        if (!gpu) {
            u32 v[3] = {0, 0, 0};
            std::memcpy(v, std::bit_cast<const void*>(address + offset), std::min<u32>(size, 12));
            vals = fmt::format(" host-vals {} {} {}", v[0], v[1], v[2]);
        }
        VideoCore::Perf::DrawLog(fmt::format("dispi-args f{} addr {:#x} size {} {}{}",
                                             VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed),
                                             address + offset, size, gpu ? "gpu" : "host", vals));
    }
    const auto [buffer, base] = buffer_cache.ObtainBuffer(address + offset, size, false);
    needs_barrier |= runtime.IsBufferAccessed(buffer, base, size);
    bound_buffers.emplace_back(buffer, base, size, vk::AccessFlagBits2::eIndirectCommandRead);

    if (needs_barrier) {
        runtime.FlushBarriers();
    }

    scheduler.EndRendering();
    pipeline->BindResources(set_writes, push_data);

    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline->Handle());
    cmdbuf.dispatchIndirect(buffer->Handle(), base);
    DebugState.IncDispatch();

    if (VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
        LogDrawTrace("disp", pipeline, &pipeline->GetStage(Shader::SwStage::Compute));
        TraceGdsAfter(pipeline->GetStage(Shader::SwStage::Compute).pgm_hash);
    }
    ResetBindings(true);
}

u64 Rasterizer::Flush() {
    const u64 current_tick = scheduler.CurrentTick();
    SubmitInfo info{};
    scheduler.Flush(info);
    return current_tick;
}

void Rasterizer::Finish() {
    scheduler.Finish();
}

void Rasterizer::OnSubmit() {
    buffer_cache.TickFrame();
    texture_cache.ProcessDownloadImages();
    texture_cache.RunGarbageCollector();
    runtime.TickFrame();
}

void Rasterizer::OnFence() {
    texture_cache.ProcessDownloadImages();
}

bool Rasterizer::BindResources(const Pipeline* pipeline) {
    if (pipeline->IsCompute()) {
        // nhlport: dispatches replaced by emulator fast paths are counted per kind for the
        // diagnostic log; they are intentional, not failures.
        if (IsComputeImageCopy(pipeline)) {
            Diag::C::cs_image_copy.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        if (IsComputeMetaClear(pipeline)) {
            Diag::C::cs_meta_clear.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        if (IsComputeImageClear(pipeline)) {
            Diag::C::cs_image_clear.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        if (inspect) { // nhlport stage 15
            InspectBeginCompute();
        }
    }

    set_write_index = 0;
    set_writes.clear();
    buffer_infos.clear();
    image_infos.clear();

    bool uses_dma = false;

    // Bind resource buffers and textures.
    Shader::Backend::Bindings binding{};
    push_data = MakeUserData(liverpool->regs);
    namespace P = VideoCore::Perf;
    const bool prof = prof_in_draw && P::prof_on; // nhlport draw profiler (Draw only)
    P::ProfLap lap;
    for (const auto* stage : pipeline->GetStages()) {
        if (!stage) {
            continue;
        }
        set_writes.resize(set_writes.size() + stage->buffers.size() + stage->images.size() +
                          stage->samplers.size());
        BindBuffers(*stage, binding, push_data);
        if (prof) {
            lap.Lap(P::ProfBuffers);
        }
        BindTextures(*stage, binding);
        if (prof) {
            lap.Lap(P::ProfTextures);
        }
        uses_dma |= stage->uses_dma;
    }

    if (uses_dma) {
        buffer_cache.SynchronizeDmaBuffers();
    }
    if (prof) {
        lap.Lap(P::ProfDma);
    }

    return true;
}

void Rasterizer::BindVertexBuffers(const GraphicsPipeline* pipeline, RecordedDraw* rec) {
    const auto& regs = liverpool->regs;
    VertexInputs<vk::VertexInputAttributeDescription2EXT> attributes;
    VertexInputs<vk::VertexInputBindingDescription2EXT> bindings;
    VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT> divisors;
    VertexInputs<AmdGpu::Buffer> guest_buffers;
    pipeline->GetVertexInputs(attributes, bindings, divisors, guest_buffers,
                              regs.vgt_instance_step_rate_0, regs.vgt_instance_step_rate_1);

    if (rec) {
        rec->set_vertex_input = instance.IsVertexInputDynamicState();
        rec->num_vertex_buffers = 0;
        if (rec->set_vertex_input) {
            rec->vi_bindings.assign(bindings.begin(), bindings.end());
            rec->vi_attributes.assign(attributes.begin(), attributes.end());
        }
    } else if (instance.IsVertexInputDynamicState()) {
        // Update current vertex inputs.
        const auto cmdbuf = scheduler.CommandBuffer();
        cmdbuf.setVertexInputEXT(bindings, attributes);
    }

    if (bindings.empty()) {
        // If there are no bindings, there is nothing further to do.
        return;
    }

    struct BufferRange {
        VAddr base_address;
        VAddr end_address;
        const VideoCore::Buffer* buffer;
        u64 offset;

        [[nodiscard]] size_t GetSize() const {
            return end_address - base_address;
        }
    };

    // Build list of ranges covering the requested buffers
    VertexInputs<BufferRange> ranges{};
    for (const auto& buffer : guest_buffers) {
        if (buffer.base_address != 0 && buffer.GetSize() > 0) {
            ranges.emplace_back(buffer.base_address, buffer.base_address + buffer.GetSize());
        }
    }

    // Merge connecting ranges together
    VertexInputs<BufferRange> ranges_merged{};
    if (!ranges.empty()) {
        std::ranges::sort(ranges, [](const BufferRange& lhv, const BufferRange& rhv) {
            return lhv.base_address < rhv.base_address;
        });
        ranges_merged.emplace_back(ranges[0]);
        for (auto range : ranges) {
            auto& prev_range = ranges_merged.back();
            if (prev_range.end_address < range.base_address) {
                ranges_merged.emplace_back(range);
            } else {
                prev_range.end_address = std::max(prev_range.end_address, range.end_address);
            }
        }
    }

    // Map buffers for merged ranges
    for (auto& range : ranges_merged) {
        const u64 size = memory->ClampRangeSize(range.base_address, range.GetSize());
        std::tie(range.buffer, range.offset) =
            buffer_cache.ObtainBuffer(range.base_address, size, false);
        needs_barrier |= runtime.IsBufferAccessed(range.buffer, range.offset, size);
        bound_buffers.emplace_back(range.buffer, range.offset, size,
                                   vk::AccessFlagBits2::eVertexAttributeRead);
    }

    // Bind vertex buffers
    VertexInputs<vk::Buffer> host_buffers;
    VertexInputs<vk::DeviceSize> host_offsets;
    VertexInputs<vk::DeviceSize> host_sizes;
    VertexInputs<vk::DeviceSize> host_strides;
    for (const auto& buffer : guest_buffers) {
        if (buffer.base_address != 0 && buffer.GetSize() > 0) {
            const auto host_buffer_info =
                std::ranges::find_if(ranges_merged, [&](const BufferRange& range) {
                    return buffer.base_address >= range.base_address &&
                           buffer.base_address < range.end_address;
                });
            ASSERT(host_buffer_info != ranges_merged.cend());
            host_buffers.emplace_back(host_buffer_info->buffer->Handle());
            host_offsets.push_back(host_buffer_info->offset + buffer.base_address -
                                   host_buffer_info->base_address);
        } else {
            host_buffers.emplace_back(VK_NULL_HANDLE);
            host_offsets.push_back(0);
        }
        host_sizes.push_back(buffer.GetSize());
        host_strides.push_back(buffer.GetStride());
    }

    const auto num_buffers = guest_buffers.size();
    if (rec) {
        rec->vb_bind2 = !instance.IsVertexInputDynamicState();
        rec->num_vertex_buffers = u32(num_buffers);
        std::copy_n(host_buffers.data(), num_buffers, rec->vb_buffers.data());
        std::copy_n(host_offsets.data(), num_buffers, rec->vb_offsets.data());
        std::copy_n(host_sizes.data(), num_buffers, rec->vb_sizes.data());
        std::copy_n(host_strides.data(), num_buffers, rec->vb_strides.data());
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    if (instance.IsVertexInputDynamicState()) {
        cmdbuf.bindVertexBuffers(0, num_buffers, host_buffers.data(), host_offsets.data());
    } else {
        cmdbuf.bindVertexBuffers2(0, num_buffers, host_buffers.data(), host_offsets.data(),
                                  host_sizes.data(), host_strides.data());
    }
}

void Rasterizer::BindIndexBuffer(u32 index_offset, RecordedDraw* rec) {
    const auto& regs = liverpool->regs;

    // Figure out index type and size.
    const bool is_index16 = regs.index_buffer_type.index_type == AmdGpu::IndexType::Index16;
    const vk::IndexType index_type = is_index16 ? vk::IndexType::eUint16 : vk::IndexType::eUint32;
    const u32 index_size = is_index16 ? sizeof(u16) : sizeof(u32);
    const VAddr index_address =
        regs.index_base_address.Address<VAddr>() + index_offset * index_size;

    // Bind index buffer.
    const u32 index_buffer_size = regs.num_indices * index_size;
    const auto [buffer, offset] =
        buffer_cache.ObtainBuffer(index_address, index_buffer_size, false);
    needs_barrier |= runtime.IsBufferAccessed(buffer, offset, index_buffer_size);
    bound_buffers.emplace_back(buffer, offset, index_buffer_size, vk::AccessFlagBits2::eIndexRead);

    if (rec) {
        rec->index_buffer = buffer->Handle();
        rec->index_offset = offset;
        rec->index_type = index_type;
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.bindIndexBuffer(buffer->Handle(), offset, index_type);
}

// nhlport: one line per draw / dispatch while the frame trace's draw window is active: GPU frame
// index, pipeline identity, colour/depth targets and every image bound to the shaders.
// nhlport: write the GPU copy of the requested buffer ranges (captures/dumpbuffer) as raw files.
void Rasterizer::DumpBuffers() {
    std::vector<std::pair<u64, u32>> reqs;
    {
        std::scoped_lock lk{VideoCore::Perf::dump_mutex};
        reqs.swap(VideoCore::Perf::dump_buffer_reqs);
    }
    VideoCore::Perf::dump_buffer_pending.store(0, std::memory_order_relaxed);
    for (const auto& [addr, size] : reqs) {
        if (addr == 0 || size == 0 || !memory->IsValidMapping(addr, size)) {
            LOG_WARNING(Render, "buffer dump: {:#x}+{} is not mapped", addr, size);
            continue;
        }
        const bool gpu_modified = buffer_cache.IsRegionGpuModified(addr, size);
        const auto [buffer, offset] = buffer_cache.ObtainBuffer(addr, size, false);
        auto& staging_pool = runtime.GetStagingPool();
        const auto staging = staging_pool.Request(size, VideoCore::MemoryType::HostCached, 4);
        const vk::BufferCopy copy = {
            .srcOffset = offset,
            .dstOffset = staging.offset,
            .size = size,
        };
        const std::array copies{copy};
        runtime.CopyBuffer(buffer, staging.buffer, copies);
        scheduler.Finish();
        staging.buffer->Invalidate(staging.offset, size);
        const auto path = Common::FS::GetUserPath(Common::FS::PathType::CapturesDir) /
                          fmt::format("buf_{:#x}_{}_f{}.raw", addr, size,
                                      VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed));
        Common::FS::IOFile file{path, Common::FS::FileAccessMode::Create};
        file.WriteSpan(std::span<const u8>{staging.mapped, size});
        LOG_WARNING(Render, "buffer dump: {:#x}+{} gpu_modified {} -> {}", addr, size, gpu_modified,
                    path.string());
    }
}

// nhlport: write the bound images listed in captures/dumpimage as raw files (once each).
void Rasterizer::DumpBoundImages() {
    std::vector<u64> addrs;
    std::vector<u32> draws;
    {
        std::scoped_lock lk{VideoCore::Perf::dump_mutex};
        addrs = VideoCore::Perf::dump_image_addrs;
        draws = VideoCore::Perf::dump_image_draws;
    }
    for (const auto image_id : bound_images) {
        auto& image = texture_cache.GetImage(image_id);
        const u64 address = image.info.guest_address;
        const auto it = std::find(addrs.begin(), addrs.end(), address);
        if (it == addrs.end()) {
            continue;
        }
        const size_t index = size_t(it - addrs.begin());
        const u32 wanted = index < draws.size() ? draws[index] : 0u;
        if (wanted != 0) {
            // count draws that render into the image; dump after the N-th one of a frame
            if (!image.binding.is_target ||
                VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed) <
                    VideoCore::Perf::dump_start_frame.load(std::memory_order_relaxed)) {
                continue;
            }
            std::scoped_lock lk{VideoCore::Perf::dump_mutex};
            if (index < VideoCore::Perf::dump_image_draws.size() &&
                --VideoCore::Perf::dump_image_draws[index] != 0) {
                continue;
            }
        }
        texture_cache.DumpImage(image_id);
        std::scoped_lock lk{VideoCore::Perf::dump_mutex};
        const auto pos = std::find(VideoCore::Perf::dump_image_addrs.begin(),
                                   VideoCore::Perf::dump_image_addrs.end(), address);
        if (pos != VideoCore::Perf::dump_image_addrs.end()) {
            const size_t i = size_t(pos - VideoCore::Perf::dump_image_addrs.begin());
            VideoCore::Perf::dump_image_addrs.erase(pos);
            if (i < VideoCore::Perf::dump_image_draws.size()) {
                VideoCore::Perf::dump_image_draws.erase(VideoCore::Perf::dump_image_draws.begin() + i);
            }
        }
        VideoCore::Perf::dump_pending.store(u32(VideoCore::Perf::dump_image_addrs.size()),
                                            std::memory_order_relaxed);
    }
}

void Rasterizer::LogDrawTrace(const char* kind, const void* pipeline, const Shader::Info* cs_info) {
    std::string line = fmt::format("dl f{} {} p={:#x} clr={:#x}", VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed),
                                   kind, reinterpret_cast<uintptr_t>(pipeline), trace_clear_mask);
    {
        const auto& regs = liverpool->regs;
        if (kind[0] == 'd' && kind[1] == 'i') { // disp
            const auto& cs = liverpool->GetCsRegs();
            line += fmt::format(" dim=[{} {} {}] tg=[{} {} {}] ud=[", cs.dim_x, cs.dim_y, cs.dim_z,
                                +cs.num_thread_x.full, +cs.num_thread_y.full, +cs.num_thread_z.full);
            for (u32 i = 0; i < 16; ++i) {
                line += fmt::format("{}{:x}", i ? " " : "", cs.user_data[i]);
            }
            line += "]";
            // constant / storage buffers of the compute shader with the first dwords of the small
            // read-only ones (constant blocks: output sizes, scales, ...)
            if (cs_info) {
                line += fmt::format(" hash={:#x}", cs_info->pgm_hash);
                for (const auto& desc : cs_info->buffers) {
                    const auto sharp = desc.GetSharp(*cs_info);
                    const VAddr addr = sharp.base_address;
                    const u32 size = sharp.GetSize();
                    line += fmt::format(" cb=[{:#x} {} {}", addr, size, desc.is_written ? "w" : "r");
                    if (!desc.is_written && size <= 1024 && addr != 0 &&
                        memory->IsValidMapping(addr, size)) {
                        const u32 n = std::min<u32>(size / 4, 48);
                        const u32* dw = std::bit_cast<const u32*>(addr);
                        line += ":";
                        for (u32 i = 0; i < n; ++i) {
                            line += fmt::format(" {:x}", dw[i]);
                        }
                    }
                    line += "]";
                }
                // nhlport trace: the flattened shader resource table as the shader reads it
                if (cs_info->flattened_ud_buf.size() > 16) {
                    line += " srt=[";
                    const u32 n = std::min<u32>(u32(cs_info->flattened_ud_buf.size()), 80);
                    for (u32 i = 16; i < n; ++i) {
                        line += fmt::format("{}{:x}", i > 16 ? " " : "", cs_info->flattened_ud_buf[i]);
                    }
                    line += "]";
                }
            }
        } else {
            const auto& vp = regs.viewports[0];
            const auto& vc = regs.viewport_control;
            const float xs = vc.xscale_enable ? vp.xscale : 1.f;
            const float ys = vc.yscale_enable ? vp.yscale : 1.f;
            const float xo = vc.xoffset_enable ? vp.xoffset : 0.f;
            const float yo = vc.yoffset_enable ? vp.yoffset : 0.f;
            line += fmt::format(" vp=[{:.0f} {:.0f} {:.0f} {:.0f}] sc=[{} {} {} {}] n={} i={}", xo - xs, yo - ys,
                                xs * 2.f, ys * 2.f, regs.screen_scissor.top_left_x,
                                regs.screen_scissor.top_left_y, regs.screen_scissor.bottom_right_x,
                                regs.screen_scissor.bottom_right_y, regs.num_indices,
                                regs.num_instances.NumInstances());
            const auto& vsc = regs.viewport_scissors[0];
            const auto& gsc = regs.generic_scissor;
            const auto& wsc = regs.window_scissor;
            line += fmt::format(" vsc=[{} {} {} {}] gsc=[{} {} {} {}] wsc=[{} {} {} {}]", +vsc.top_left_x,
                                +vsc.top_left_y, +vsc.bottom_right_x, +vsc.bottom_right_y, +gsc.top_left_x,
                                +gsc.top_left_y, +gsc.bottom_right_x, +gsc.bottom_right_y, +wsc.top_left_x,
                                +wsc.top_left_y, +wsc.bottom_right_x, +wsc.bottom_right_y);
        }
    }
    for (u32 cb = 0; cb < AmdGpu::NUM_COLOR_BUFFERS; ++cb) {
        const auto& [image_id, desc] = cb_descs[cb];
        if (!image_id || !(trace_mrt_mask & (1u << cb))) {
            continue;
        }
        const auto& i = texture_cache.GetImage(image_id).info;
        const VAddr cmask = liverpool->regs.color_buffers[cb].CmaskAddress();
        line += fmt::format(" rt{}=[id {} {:#x} {} {}x{} m{} l{} cm={:#x}:{}]", cb, image_id.index,
                            desc.Info().guest_address, vk::to_string(desc.Info().pixel_format),
                            desc.Info().size.width, desc.Info().size.height, i.resources.levels,
                            i.resources.layers, cmask, texture_cache.IsMeta(cmask) ? "m" : "-");
    }
    if (db_desc.image_id) {
        line += fmt::format(" db=[id {} {:#x} {} {}x{}]", db_desc.image_id.index, db_desc.desc.Info().guest_address,
                            vk::to_string(db_desc.desc.Info().pixel_format), db_desc.desc.Info().size.width,
                            db_desc.desc.Info().size.height);
    }
    if (kind[0] == 'd' && kind[1] == 'r') {
        const auto* gp = static_cast<const GraphicsPipeline*>(pipeline);
        line += fmt::format(" vs={:#x}", gp->GetStage(Shader::SwStage::Vertex).pgm_hash);
        VertexInputs<vk::VertexInputAttributeDescription2EXT> attributes;
        VertexInputs<vk::VertexInputBindingDescription2EXT> bindings;
        VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT> divisors;
        VertexInputs<AmdGpu::Buffer> guest_buffers;
        gp->GetVertexInputs(attributes, bindings, divisors, guest_buffers,
                            liverpool->regs.vgt_instance_step_rate_0,
                            liverpool->regs.vgt_instance_step_rate_1);
        for (const auto& a : attributes) {
            line += fmt::format(" va=[l{} b{} {} +{}]", a.location, a.binding, vk::to_string(a.format),
                                a.offset);
        }
        for (size_t i = 0; i < guest_buffers.size(); ++i) {
            const auto& vb = guest_buffers[i];
            const VAddr addr = vb.base_address;
            const u32 size = vb.GetSize();
            const u32 stride = i < bindings.size() ? bindings[i].stride : 0;
            line += fmt::format(" vb=[{:#x} s{} {}", addr, stride, size);
            if (addr != 0 && size != 0 && memory->IsValidMapping(addr, std::min<u32>(size, 256))) {
                const u32 n = std::min<u32>(size / 4, 64);
                const u32* dw = std::bit_cast<const u32*>(addr);
                line += ":";
                for (u32 k = 0; k < n; ++k) {
                    line += fmt::format(" {:x}", dw[k]);
                }
            }
            line += "]";
        }
        {
            const auto& vs_info = gp->GetStage(Shader::SwStage::Vertex);
            for (const auto& desc : vs_info.buffers) {
                const auto sharp = desc.GetSharp(vs_info);
                line += fmt::format(" vsb=[{:#x} st{} {} df{} nf{}{}", sharp.base_address,
                                    sharp.GetStride(), sharp.GetSize(), u32(sharp.GetDataFmt()),
                                    u32(sharp.GetNumberFmt()), desc.is_written ? " w" : "");
                // first 128 bytes (the vertices of small UI quads start at index 0)
                const VAddr vaddr = sharp.base_address;
                const u32 vbytes = std::min<u32>(sharp.GetSize(), 128);
                if (vaddr != 0 && vbytes >= 4 && memory->IsValidMapping(vaddr, vbytes)) {
                    const u32* dw = std::bit_cast<const u32*>(vaddr);
                    line += ":";
                    for (u32 k = 0; k < vbytes / 4; ++k) {
                        line += fmt::format(" {:x}", dw[k]);
                    }
                }
                line += "]";
            }
            const auto& ir = liverpool->regs;
            const VAddr ib = ir.index_base_address.Address<VAddr>();
            const u32 ni = ir.num_indices;
            line += fmt::format(" ib=[{:#x} n{} {}", ib, ni,
                                ir.index_buffer_type.index_type == AmdGpu::IndexType::Index16 ? "u16" : "u32");
            if (ib != 0 && ni != 0 && memory->IsValidMapping(ib, 64)) {
                line += ":";
                if (ir.index_buffer_type.index_type == AmdGpu::IndexType::Index16) {
                    const u16* ix = std::bit_cast<const u16*>(ib);
                    for (u32 k = 0; k < std::min<u32>(ni, 12); ++k) {
                        line += fmt::format(" {}", ix[k]);
                    }
                } else {
                    const u32* ix = std::bit_cast<const u32*>(ib);
                    for (u32 k = 0; k < std::min<u32>(ni, 12); ++k) {
                        line += fmt::format(" {}", ix[k]);
                    }
                }
            }
            line += "]";
        }
        const auto& r = liverpool->regs;
        const auto& vp0 = r.viewports[0];
        line += fmt::format(" vz=[{:.6g} {:.6g} {}{}] dc=[{}{} f{} cs{}]", vp0.zscale, vp0.zoffset,
                            u32(r.viewport_control.zscale_enable),
                            u32(r.viewport_control.zoffset_enable), u32(r.depth_control.depth_enable),
                            u32(r.depth_control.depth_write_enable), u32(r.depth_control.depth_func),
                            u32(r.clipper_control.clip_space));
    }
    if (kind[0] == 'd' && kind[1] == 'r' && cs_info) {
        const auto& bc = liverpool->regs.blend_control[0];
        line += fmt::format(" ps={:#x} bl=[{} s{} d{} f{} as{} ad{} af{} sep{}]", cs_info->pgm_hash,
                            u32(bc.enable), u32(bc.color_src_factor), u32(bc.color_dst_factor),
                            u32(bc.color_func), u32(bc.alpha_src_factor), u32(bc.alpha_dst_factor),
                            u32(bc.alpha_func), u32(bc.separate_alpha_blend));
        for (const auto& desc : cs_info->buffers) {
            const auto sharp = desc.GetSharp(*cs_info);
            const VAddr addr = sharp.base_address;
            const u32 size = sharp.GetSize();
            if (desc.is_written || size == 0 || size > 256 || addr == 0 ||
                !memory->IsValidMapping(addr, size)) {
                continue;
            }
            line += fmt::format(" cb=[{:#x} {} r:", addr, size);
            const u32 n = std::min<u32>(size / 4, 32);
            const u32* dw = std::bit_cast<const u32*>(addr);
            for (u32 i = 0; i < n; ++i) {
                line += fmt::format(" {:x}", dw[i]);
            }
            line += "]";
        }
    }
    if (cs_info) {
        for (const auto& desc : cs_info->images) {
            const auto sharp = desc.GetSharp(*cs_info);
            line += fmt::format(" t=[{:#x} {}x{} p{} f{}{}]", sharp.Address(), +sharp.width + 1,
                                +sharp.height + 1, +sharp.pitch + 1, u32(sharp.GetDataFmt()),
                                desc.is_written ? " w" : "");
        }
    }
    for (const auto image_id : bound_images) {
        const auto& i = texture_cache.GetImage(image_id).info;
        line += fmt::format(" b=[id {} {:#x} {} {}x{} m{} l{} d{}]", image_id.index, i.guest_address,
                            vk::to_string(i.pixel_format), i.size.width, i.size.height, i.resources.levels,
                            i.resources.layers, u32(i.props.is_depth));
    }
    VideoCore::Perf::draw_index.fetch_add(1, std::memory_order_relaxed);
    VideoCore::Perf::DrawLog(std::move(line));
}

// nhlport: hotkey capture: raw dump of every image bound to the current dispatch (UI composite).
// nhlport trace: GDS counters once the GPU has executed everything recorded so far
void Rasterizer::TraceGdsAfter(u64 pgm_hash) {
    static constexpr u64 watched[] = {0x172839d0ull, 0x55714361ull, 0xe7e4752cull, 0xccd3f3b4ull,
                                      0xa5821966ull, 0xeab78653ull, 0xf85763dcull, 0x5fddf9ecull};
    if (std::find(std::begin(watched), std::end(watched), pgm_hash) == std::end(watched)) {
        return;
    }
    scheduler.Finish();
    const auto* gds = buffer_cache.GetGdsBuffer();
    const u32* dw = std::bit_cast<const u32*>(gds->mapped_data.data());
    std::string dws;
    for (u32 i = 0; i < 16; ++i) {
        dws += fmt::format("{}{}", i ? " " : "", dw[i]);
    }
    VideoCore::Perf::DrawLog(fmt::format("gds-after f{} hash={:#x} dw0-15 [{}]",
                                         VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed),
                                         pgm_hash, dws));
}

void Rasterizer::DumpAllBoundImages() {
    u32 count = 0;
    for (const auto image_id : bound_images) {
        texture_cache.DumpImage(image_id);
        ++count;
    }
    {
        // nhlport trace: the GDS contents (tile list counters) once the GPU is idle
        scheduler.Finish();
        const auto* gds = buffer_cache.GetGdsBuffer();
        const auto path = Common::FS::GetUserPath(Common::FS::PathType::CapturesDir) /
                          fmt::format("gds_f{}.bin", VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed));
        Common::FS::IOFile file{path, Common::FS::FileAccessMode::Create};
        file.WriteSpan(std::span<const u8>{gds->mapped_data.data(), gds->mapped_data.size()});
        std::string dws;
        const u32* dw = std::bit_cast<const u32*>(gds->mapped_data.data());
        for (u32 i = 0; i < 24; ++i) {
            dws += fmt::format("{}{}", i ? " " : "", dw[i]);
        }
        VideoCore::Perf::DrawLog(fmt::format("gds f{} dw0-23 [{}]",
                                             VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed), dws));
    }
    std::string line = fmt::format("dump-cs f{} hash={:#x} images={}",
                                   VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed),
                                   last_dispatch_hash, count);
    LOG_WARNING(Render, "{}", line);
    if (VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
        VideoCore::Perf::DrawLog(std::move(line));
    }
}

void Rasterizer::ResetBindings(bool is_compute) {
    if (VideoCore::Perf::dump_pending.load(std::memory_order_relaxed) != 0) {
        DumpBoundImages();
    }
    // The dump waits for the draw log to be active so the dumped frame is the logged one.
    if (is_compute && last_dispatch_hash != 0 &&
        VideoCore::Perf::draw_trace.load(std::memory_order_relaxed) != 0 &&
        Diag::CaptureMatchesDispatch(last_dispatch_hash)) {
        DumpAllBoundImages();
        VideoCore::Perf::dump_cs_pending.store(0, std::memory_order_relaxed);
    }
    last_dispatch_hash = 0;
    if (VideoCore::Perf::dump_buffer_pending.load(std::memory_order_relaxed) != 0) {
        DumpBuffers();
    }
    for (auto& image_id : bound_images) {
        texture_cache.GetImage(image_id).binding = {};
    }
    for (const auto [buffer, offset, size, src_access] : bound_buffers) {
        const auto dst_stage = is_compute ? vk::PipelineStageFlagBits2::eComputeShader
                                          : vk::PipelineStageFlagBits2::eAllGraphics;
        runtime.AccessBuffer(buffer, offset, size, dst_stage, src_access);
    }
    bound_images.clear();
    bound_buffers.clear();
    needs_barrier = false;
    desc_memo.NextDraw();
}

/// nhlport: whether a compute shader has the shape of a metadata clear: one constant buffer read,
/// one buffer written, no images, at least 64 threads per group. Metadata surfaces are only known
/// by address, and NHL 24 reuses that memory while the old surface is still cached, so an
/// unrelated shader writing there used to be skipped. Skipping one that prepares the arguments of
/// a later indirect dispatch can hang the GPU ("Device lost"). The dispatch size is not looked at:
/// this also runs for indirect dispatches, where the registers do not hold it.
/// NHLPORT_META_STRICT=0 goes back to matching on the address alone.
static bool HasMetaClearShape(const Shader::Info& info, u32 threads_per_group) {
    static const bool strict = [] {
        const char* env = std::getenv("NHLPORT_META_STRICT");
        return !env || env[0] != '0';
    }();
    if (!strict) {
        return true;
    }
    u32 num_read = 0;
    u32 num_written = 0;
    for (const auto& desc : info.buffers) {
        if (!desc.IsSpecial()) {
            ++(desc.is_written ? num_written : num_read);
        }
    }
    return info.images.empty() && num_written == 1 && num_read <= 1 && threads_per_group >= 64;
}

bool Rasterizer::IsComputeMetaClear(const Pipeline* pipeline) {
    if (!pipeline->IsCompute()) {
        return false;
    }

    // Most of the time when a metadata is updated with a shader it gets cleared. It means
    // we can skip the whole dispatch and update the tracked state instead. Also, it is not
    // intended to be consumed and in such rare cases (e.g. HTile introspection, CRAA) we
    // will need its full emulation anyways.
    const auto& info = pipeline->GetStage(Shader::SwStage::Compute);

    // Assume if a shader reads metadata, it is a copy shader.
    for (const auto& desc : info.buffers) {
        const VAddr address = desc.GetSharp(info).base_address;
        if (!desc.IsSpecial() && !desc.is_written && texture_cache.IsMeta(address)) {
            return false;
        }
    }

    // Metadata surfaces are tiled and thus need address calculation to be written properly.
    // If a shader wants to encode HTILE, for example, from a depth image it will have to compute
    // proper tile address from dispatch invocation id. This address calculation contains an xor
    // operation so use it as a heuristic for metadata writes that are probably not clears.
    if (!info.has_bitwise_xor) {
        // Assume if a shader writes metadata without address calculation, it is a clear shader.
        const auto& cs_regs = liverpool->GetCsRegs();
        const u32 threads_per_group = u32(cs_regs.num_thread_x.full) *
                                      u32(cs_regs.num_thread_y.full) *
                                      u32(cs_regs.num_thread_z.full);
        const bool clear_shape = HasMetaClearShape(info, threads_per_group);
        for (const auto& desc : info.buffers) {
            const VAddr address = desc.GetSharp(info).base_address;
            if (!clear_shape) {
                if (!desc.IsSpecial() && desc.is_written && texture_cache.IsMeta(address)) {
                    // The memory now holds something else: forget the surface and run the shader.
                    static std::atomic<u64> num_kept{0};
                    const u64 n = num_kept.fetch_add(1, std::memory_order_relaxed) + 1;
                    if (n <= 40 || n % 500 == 0) {
                        LOG_INFO(Render_Vulkan,
                                 "nhlport: kept shader #{} cs {:#x} ({} threads, {} buffers) that "
                                 "writes to old metadata {:#x} ({})",
                                 n, info.pgm_hash, threads_per_group, info.buffers.size(), address,
                                 texture_cache.DescribeMeta(address));
                    }
                    texture_cache.DropMeta(address);
                }
                continue;
            }
            if (!desc.IsSpecial() && desc.is_written && texture_cache.ClearMeta(address)) {
                // Assume all slices were updates
                LOG_TRACE(Render_Vulkan, "Metadata update skipped");
                if (VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
                    VideoCore::Perf::DrawLog(fmt::format("meta-cs-clear f{} @ {:#x} p={:#x}",
                                                         VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed),
                                                         address, reinterpret_cast<uintptr_t>(pipeline)));
                }
                if (Diag::Enabled()) {
                    const auto& cs_pgm = liverpool->GetCsRegs();
                    Diag::NoteComputeShortcut(
                        "meta-clear", info.pgm_hash, address,
                        fmt::format("{} @ {:#x} marked cleared instead of running the shader; "
                                    "dispatch [{}x{}x{}] threads [{}x{}x{}], {} buffers",
                                    texture_cache.DescribeMeta(address), address, cs_pgm.dim_x,
                                    cs_pgm.dim_y, cs_pgm.dim_z, cs_pgm.num_thread_x.full,
                                    cs_pgm.num_thread_y.full, cs_pgm.num_thread_z.full,
                                    info.buffers.size()));
                }
                return true;
            }
        }
    }
    return false;
}

bool Rasterizer::IsComputeImageCopy(const Pipeline* pipeline) {
    if (!pipeline->IsCompute()) {
        return false;
    }

    // Ensure shader only has 2 bound buffers
    const auto& cs_pgm = liverpool->GetCsRegs();
    const auto& info = pipeline->GetStage(Shader::SwStage::Compute);
    if (cs_pgm.num_thread_x.full != 64 || info.buffers.size() < 2 || info.buffers.size() > 3 ||
        !info.images.empty()) {
        return false;
    }

    // Those 2 buffers must both be formatted. One must be source and another destination.
    const auto& desc0 = info.buffers[0];
    const auto& desc1 = info.buffers[1];
    if (!desc0.is_formatted || !desc1.is_formatted || desc0.is_written == desc1.is_written) {
        return false;
    }
    if (info.buffers.size() == 3 && info.buffers[2].buffer_type != Shader::BufferType::Flatbuf) {
        return false;
    }

    // Buffers must have the same size and each thread of the dispatch must copy 1 dword of data
    const AmdGpu::Buffer buf0 = desc0.GetSharp(info);
    const AmdGpu::Buffer buf1 = desc1.GetSharp(info);
    if (buf0.GetSize() != buf1.GetSize() || cs_pgm.dim_x != (buf0.GetSize() / 256)) {
        return false;
    }

    // Find images the buffer alias
    const auto image0_id = texture_cache.FindImageFromRange(buf0.base_address, buf0.GetSize());
    if (!image0_id) {
        return false;
    }
    const auto image1_id =
        texture_cache.FindImageFromRange(buf1.base_address, buf1.GetSize(), false);
    if (!image1_id) {
        return false;
    }

    // Image copy must be valid
    VideoCore::Image& image0 = texture_cache.GetImage(image0_id);
    VideoCore::Image& image1 = texture_cache.GetImage(image1_id);
    if (image0.info.guest_size != image1.info.guest_size ||
        image0.info.pitch != image1.info.pitch || image0.info.guest_size != buf0.GetSize() ||
        image0.info.num_bits != image1.info.num_bits) {
        return false;
    }

    // Perform image copy
    VideoCore::Image& src_image = desc0.is_written ? image1 : image0;
    VideoCore::Image& dst_image = desc0.is_written ? image0 : image1;
    if (Diag::Enabled()) {
        Diag::NoteComputeShortcut(
            "image-copy", info.pgm_hash, dst_image.info.guest_address,
            fmt::format("{}x{} {} @ {:#x} -> {}x{} {} @ {:#x} ({} KB) done as a Vulkan image copy",
                        src_image.info.size.width, src_image.info.size.height,
                        vk::to_string(src_image.info.pixel_format), src_image.info.guest_address,
                        dst_image.info.size.width, dst_image.info.size.height,
                        vk::to_string(dst_image.info.pixel_format), dst_image.info.guest_address,
                        src_image.info.guest_size >> 10));
    }
    runtime.CopyColorAndDepth(&src_image, &dst_image);
    return true;
}

bool Rasterizer::IsComputeImageClear(const Pipeline* pipeline) {
    if (!pipeline->IsCompute()) {
        return false;
    }

    // Ensure shader only has 2 bound buffers
    const auto& cs_pgm = liverpool->GetCsRegs();
    const auto& info = pipeline->GetStage(Shader::SwStage::Compute);
    if (cs_pgm.num_thread_x.full != 64 || info.buffers.size() < 2 || info.buffers.size() > 3 ||
        !info.images.empty()) {
        return false;
    }

    // From those 2 buffers, first must hold the clear vector and second the image being cleared
    const auto& desc0 = info.buffers[0];
    const auto& desc1 = info.buffers[1];
    if (desc0.is_formatted || !desc1.is_formatted || desc0.is_written || !desc1.is_written) {
        return false;
    }
    if (info.buffers.size() == 3 && info.buffers[2].buffer_type != Shader::BufferType::Flatbuf) {
        return false;
    }

    // First buffer must have size of vec4 and second the size of a single layer
    const AmdGpu::Buffer buf0 = desc0.GetSharp(info);
    const AmdGpu::Buffer buf1 = desc1.GetSharp(info);
    const u32 buf1_bpp = AmdGpu::NumBitsPerBlock(buf1.GetDataFmt());
    if (buf0.GetSize() != 16 || (cs_pgm.dim_x * 128ULL * (buf1_bpp / 8)) != buf1.GetSize()) {
        return false;
    }

    // Find image the buffer alias
    const auto image1_id =
        texture_cache.FindImageFromRange(buf1.base_address, buf1.GetSize(), false);
    if (!image1_id) {
        return false;
    }

    // Image clear must be valid
    VideoCore::Image& image1 = texture_cache.GetImage(image1_id);
    if (image1.info.guest_size != buf1.GetSize() || image1.info.num_bits != buf1_bpp ||
        image1.info.props.is_depth) {
        return false;
    }

    // Perform image clear
    const float* values = reinterpret_cast<float*>(buf0.base_address);
    const vk::ClearValue clear = {
        .color = {.float32 = std::array<float, 4>{values[0], values[1], values[2], values[3]}},
    };
    const VideoCore::SubresourceRange range = {
        .base =
            {
                .level = 0,
                .layer = 0,
            },
        .extent = image1.info.resources,
    };
    if (Diag::Enabled()) {
        Diag::NoteComputeShortcut(
            "image-clear", info.pgm_hash, image1.info.guest_address,
            fmt::format("{}x{} {} mips {} layers {} @ {:#x} cleared to ({:.3f}, {:.3f}, {:.3f}, "
                        "{:.3f}) with vkCmdClearColorImage",
                        image1.info.size.width, image1.info.size.height,
                        vk::to_string(image1.info.pixel_format), image1.info.resources.levels,
                        image1.info.resources.layers, image1.info.guest_address, values[0],
                        values[1], values[2], values[3]));
    }
    runtime.ClearImage(&image1, range, clear);
    return true;
}

void Rasterizer::BindBuffers(const Shader::Info& stage, Shader::Backend::Bindings& binding,
                             Shader::PushData& push_data) {
    const u64 alignment = instance.StorageMinAlignment();
    namespace P = VideoCore::Perf;
    const bool prof = prof_in_draw && P::prof_on; // nhlport draw profiler
    P::bufin_active = prof && P::buf_prof_on;      // nhlport stage 11a buffer timers
    for (const auto& desc : stage.buffers) {
        const auto src_access =
            vk::AccessFlagBits2::eShaderRead |
            (desc.is_written ? vk::AccessFlagBits2::eShaderWrite : vk::AccessFlagBits2::eNone);
        const u64 t_special = P::ProfT(prof);
        if (desc.IsSpecial()) {
            if (desc.buffer_type == Shader::BufferType::GdsBuffer) {
                const auto* gds_buf = buffer_cache.GetGdsBuffer();
                buffer_infos.emplace_back(gds_buf->Handle(), 0, gds_buf->SizeBytes());
                needs_barrier |=
                    runtime.IsBufferAccessed(gds_buf, 0, gds_buf->SizeBytes(), desc.is_written);
                bound_buffers.emplace_back(gds_buf, 0, gds_buf->SizeBytes(), src_access);
            } else if (desc.buffer_type == Shader::BufferType::Flatbuf) {
                auto& vk_buffer = buffer_cache.GetStreamBuffer();
                const u32 ubo_size = stage.flattened_ud_buf.size() * sizeof(u32);
                const u64 offset =
                    vk_buffer.Copy(stage.flattened_ud_buf.data(), ubo_size, alignment);
                buffer_infos.emplace_back(vk_buffer.Handle(), offset, ubo_size);
            } else if (desc.buffer_type == Shader::BufferType::ClipPlanes) {
                // Permutations compiled without enabled planes never read the buffer, so the
                // declared binding is satisfied with a null descriptor instead of a copy.
                if (liverpool->regs.clipper_control.user_clip_plane_enable == 0) {
                    buffer_infos.emplace_back(VK_NULL_HANDLE, 0, VK_WHOLE_SIZE);
                } else {
                    auto& vk_buffer = buffer_cache.GetStreamBuffer();
                    std::array<float, AmdGpu::NUM_CLIP_PLANES * 4> planes{};
                    for (u32 i = 0; i < AmdGpu::NUM_CLIP_PLANES; ++i) {
                        const auto& plane = liverpool->regs.clip_user_data[i];
                        planes[i * 4 + 0] = std::bit_cast<float>(plane.data_x);
                        planes[i * 4 + 1] = std::bit_cast<float>(plane.data_y);
                        planes[i * 4 + 2] = std::bit_cast<float>(plane.data_z);
                        planes[i * 4 + 3] = std::bit_cast<float>(plane.data_w);
                    }
                    const u32 ubo_size = static_cast<u32>(sizeof(planes));
                    const u64 offset = vk_buffer.Copy(planes.data(), ubo_size, alignment);
                    buffer_infos.emplace_back(vk_buffer.Handle(), offset, ubo_size);
                }
            } else if (desc.buffer_type == Shader::BufferType::BdaPagetable) {
                const auto* bda_buffer = buffer_cache.GetBdaPageTableBuffer();
                buffer_infos.emplace_back(bda_buffer->Handle(), 0, bda_buffer->SizeBytes());
            } else if (desc.buffer_type == Shader::BufferType::FaultBuffer) {
                const auto* fault_buffer = buffer_cache.GetFaultBuffer();
                buffer_infos.emplace_back(fault_buffer->Handle(), 0, fault_buffer->SizeBytes());
            } else if (desc.buffer_type == Shader::BufferType::SharedMemory) {
                auto& lds_buffer = buffer_cache.GetStreamBuffer();
                const auto& cs_program = liverpool->GetCsRegs();
                const auto lds_size = cs_program.SharedMemSize() * cs_program.NumWorkgroups();
                const auto [data, offset] = lds_buffer.Map(lds_size, alignment);
                std::memset(data, 0, lds_size);
                lds_buffer.Commit();
                buffer_infos.emplace_back(lds_buffer.Handle(), offset, lds_size);
            } else {
                UNREACHABLE_MSG("Unexpected buffer type {}", u32(desc.buffer_type));
            }
            P::ProfSubAdd(prof, P::SubBufSpecial, t_special);
        } else {
            const u64 t_clamp = P::BiT();
            const auto vsharp = desc.GetSharp(stage);
            if (vsharp.base_address == 0 || vsharp.GetSize() == 0) {
                buffer_infos.emplace_back(VK_NULL_HANDLE, 0, VK_WHOLE_SIZE);
            } else {
                const u64 size = memory->ClampRangeSize(vsharp.base_address, vsharp.GetSize());
                P::BiAdd(P::BiClamp, t_clamp);
                if (size != vsharp.GetSize()) {
                    LOG_ERROR(Render, "Clamped size from {} to {} for stage {:#x}",
                              vsharp.GetSize(), size, stage.pgm_hash);
                }
                const u64 t_obtain = P::ProfT(prof);
                buffer_cache.reader_hash = stage.pgm_hash;
                const auto [buffer, offset] = buffer_cache.ObtainBuffer(
                    vsharp.base_address, size, desc.is_written, desc.is_formatted);
                const u64 t_rest = P::BiT();
                if (prof) {
                    const bool streamed = static_cast<const void*>(buffer) ==
                                          static_cast<const void*>(&buffer_cache.GetStreamBuffer());
                    P::ProfSubAdd(prof, streamed ? P::SubBufStream : P::SubBufArena, t_obtain);
                    if (streamed) {
                        P::ProfAdd(P::prof_stream_n, 1);
                        P::ProfAdd(P::prof_stream_bytes, size);
                    } else {
                        P::ProfAdd(P::prof_arena_n, 1);
                    }
                }
                const u64 offset_aligned = Common::AlignDown(offset, alignment);
                const u64 adjust = offset - offset_aligned;
                if (adjust % 4 != 0) {
                    LOG_WARNING(Render_Vulkan, "Buffer binding in shader {:#x} isn't dword aligned",
                                stage.pgm_hash);
                }
                push_data.AddOffset(binding.buffer, adjust);
                buffer_infos.emplace_back(buffer->Handle(), offset_aligned, size + adjust);
                bound_buffers.emplace_back(buffer, offset, size, src_access);
                P::BiAdd(P::BiRest, t_rest);
                if (desc.is_written) {
                    // Raw storage-buffer writes can also make an aliased cached image stale.
                    const u64 t_inval = P::ProfT(prof);
                    VideoCore::Perf::inval_source = "shader-buffer";
                    texture_cache.InvalidateMemoryFromGPU(vsharp.base_address, size);
                    P::ProfSubAdd(prof, P::SubBufInval, t_inval);
                }
                const u64 t_access = P::ProfT(prof);
                needs_barrier |= runtime.IsBufferAccessed(buffer, offset, size, desc.is_written);
                P::ProfSubAdd(prof, P::SubBufAccess, t_access);
            }
        }

        auto& set_write = set_writes[set_write_index++];
        set_write.dstSet = VK_NULL_HANDLE;
        set_write.dstBinding = binding.unified++;
        set_write.dstArrayElement = 0;
        set_write.descriptorCount = 1;
        set_write.descriptorType = vk::DescriptorType::eStorageBuffer;
        set_write.pBufferInfo = &buffer_infos.back();
        ++binding.buffer;
    }
    P::bufin_active = false;
}

void Rasterizer::BindTextures(const Shader::Info& stage, Shader::Backend::Bindings& binding) {
    const u32 first_image_idx = image_infos.size();
    const bool prof = prof_in_draw && VideoCore::Perf::prof_on; // nhlport draw profiler
    // To emulate storing to explicit mip levels, build a descriptor array with each mip level.
    boost::container::small_vector<u32, 8> image_descriptor_array_sizes;

    u32 num_images{};
    for (const auto& image_desc : stage.images) {
        const auto tsharp = image_desc.GetSharp(stage);
        const auto data_fmt = tsharp.GetDataFmt();
        const auto num_fmt = tsharp.GetNumberFmt();
        if (tsharp.Address() == 0 || data_fmt == AmdGpu::DataFormat::FormatInvalid) {
            image_bindings[num_images++].image_id = {};
            image_descriptor_array_sizes.push_back(1);
            continue;
        }

        if (!memory->IsValidGpuMapping(tsharp.Address(), 0) ||
            !magic_enum::enum_contains(data_fmt) || !magic_enum::enum_contains(num_fmt)) {
            LOG_WARNING(Render_Vulkan,
                        "Rejecting invalid T# address={:#x}, pitch={}, width={}, "
                        "data_format={}, num_format={}",
                        tsharp.Address(), tsharp.pitch, tsharp.width, static_cast<u32>(data_fmt),
                        static_cast<u32>(num_fmt));
            image_bindings[num_images++].image_id = {};
            image_descriptor_array_sizes.push_back(1);
            continue;
        }

        const Shader::MipStorageFallbackMode mip_fallback_mode = image_desc.mip_fallback_mode;
        const u32 num_bindings = image_desc.NumBindings(stage);

        for (auto i = 0; i < num_bindings; i++) {
            auto& [image_id, desc] = image_bindings[num_images++];
            const u64 t0 = VideoCore::Perf::ProfT(prof);
            desc_memo.Texture(&desc, tsharp, image_desc);

            if (mip_fallback_mode == Shader::MipStorageFallbackMode::ConstantIndex) {
                ASSERT(num_bindings == 1);
                desc.view_info.range.base.level += image_desc.constant_mip_index;
                desc.view_info.range.extent.levels = 1;
            } else if (mip_fallback_mode == Shader::MipStorageFallbackMode::DynamicIndex) {
                desc.view_info.range.base.level += i;
                desc.view_info.range.extent.levels = 1;
            }

            image_id = texture_cache.FindImage(desc);
            auto* image = &texture_cache.GetImage(image_id);
            if (auto depth_image_id = texture_cache.GetAssociatedDepth(*image)) {
                // If this image has an associated depth image, it's a stencil attachment.
                // Redirect the access to the actual depth-stencil buffer.
                image_id = depth_image_id;
                image = &texture_cache.GetImage(image_id);
            }
            if (image->binding.is_bound) {
                // The image is already bound. In case if it is about to be used as storage we
                // need to force general layout on it.
                image->binding.force_general |= image_desc.is_written;
            }
            image->binding.is_bound = 1u;
            VideoCore::Perf::ProfSubAdd(prof, VideoCore::Perf::SubTexFind, t0);
        }

        image_descriptor_array_sizes.push_back(num_bindings);
    }

    // Second pass to re-bind images that were updated after binding
    for (u32 i = 0; i < num_images; ++i) {
        auto& [image_id, desc] = image_bindings[i];
        bool is_storage = desc.type == VideoCore::TextureCache::BindingType::Storage;
        if (!image_id) {
            image_infos.emplace_back(VK_NULL_HANDLE, VK_NULL_HANDLE, vk::ImageLayout::eGeneral);
        } else {
            if (auto& old_image = texture_cache.GetImage(image_id);
                old_image.binding.needs_rebind) {
                old_image.binding = {};
                image_id = texture_cache.FindImage(desc);
            }

            bound_images.emplace_back(image_id);
            if (inspect) { // nhlport stage 15: who reads what
                InspectImage(image_id, is_storage);
            }

            const u64 t_view = VideoCore::Perf::ProfT(prof);
            auto& image = texture_cache.GetImage(image_id);
            auto& image_view = texture_cache.FindTexture(image_id, desc);
            const auto binding = image.binding;
            VideoCore::Perf::ProfSubAdd(prof, VideoCore::Perf::SubTexView, t_view);
            const u64 t_transit = VideoCore::Perf::ProfT(prof);

            // The image is either bound as storage in a separate descriptor or bound as render
            // target in feedback loop. Depth images are excluded because they can't be bound as
            // storage and feedback loop doesn't make sense for them
            if ((binding.force_general || binding.is_target) && !image.info.props.is_depth) {
                if (instance.IsAttachmentFeedbackLoopLayoutSupported() && image.binding.is_target) {
                    needs_barrier |= runtime.Transit(
                        &image, vk::ImageLayout::eAttachmentFeedbackLoopOptimalEXT,
                        vk::PipelineStageFlagBits2::eAllGraphics, vk::AccessFlagBits2::eShaderRead);
                } else {
                    needs_barrier |= runtime.Transit(
                        &image, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eAllCommands,
                        vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
                        desc.view_info.range);
                }
            } else {
                if (is_storage) {
                    needs_barrier |= runtime.Transit(
                        &image, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eAllCommands,
                        vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
                        desc.view_info.range);
                } else {
                    const auto new_layout = image.info.props.is_depth
                                                ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                                                : vk::ImageLayout::eShaderReadOnlyOptimal;
                    needs_barrier |= runtime.Transit(
                        &image, new_layout, vk::PipelineStageFlagBits2::eAllCommands,
                        vk::AccessFlagBits2::eShaderRead, desc.view_info.range);
                }
            }
            image.usage.storage |= is_storage;
            image.usage.texture |= !is_storage;
            VideoCore::Perf::ProfSubAdd(prof, VideoCore::Perf::SubTexTransit, t_transit);

            image_infos.emplace_back(VK_NULL_HANDLE, *image_view.image_view,
                                     image.backing->state.layout);
        }
    }

    u32 image_info_idx = first_image_idx;
    u32 image_binding_idx = 0;
    for (u32 array_size : image_descriptor_array_sizes) {
        const auto& [_, desc] = image_bindings[image_binding_idx];
        const bool is_storage = desc.type == VideoCore::TextureCache::BindingType::Storage;
        auto& set_write = set_writes[set_write_index++];
        set_write.dstSet = VK_NULL_HANDLE;
        set_write.dstBinding = binding.unified;
        set_write.dstArrayElement = 0;
        set_write.descriptorCount = array_size;
        set_write.descriptorType =
            is_storage ? vk::DescriptorType::eStorageImage : vk::DescriptorType::eSampledImage;
        set_write.pImageInfo = &image_infos[image_info_idx];

        image_info_idx += array_size;
        image_binding_idx += array_size;
        binding.unified += array_size;
    }

    for (const auto& sampler : stage.samplers) {
        auto ssharp = sampler.GetSharp(stage);
        if (!ssharp.Valid() || (ssharp.border_color_type.Value() == AmdGpu::BorderColor::Custom &&
                                liverpool->regs.ta_bc_base.Address() == 0)) {
            LOG_WARNING(Render_Vulkan,
                        "Rejecting invalid S# max_aniso={}, filter_mode={}, mip_filter={}, "
                        "border_color_type={}, border_color_base={:#x}",
                        static_cast<u32>(ssharp.max_aniso.Value()),
                        static_cast<u32>(ssharp.filter_mode.Value()),
                        static_cast<u32>(ssharp.mip_filter.Value()),
                        static_cast<u32>(ssharp.border_color_type.Value()),
                        liverpool->regs.ta_bc_base.Address());
            ssharp = AmdGpu::Sampler{};
        }
        const auto vk_sampler =
            texture_cache.GetSampler(ssharp, liverpool->regs.ta_bc_base, sampler.is_depth);
        image_infos.emplace_back(vk_sampler, VK_NULL_HANDLE, vk::ImageLayout::eGeneral);
        auto& set_write = set_writes[set_write_index++];
        set_write.dstSet = VK_NULL_HANDLE;
        set_write.dstBinding = binding.unified++;
        set_write.dstArrayElement = 0;
        set_write.descriptorCount = 1;
        set_write.descriptorType = vk::DescriptorType::eSampler;
        set_write.pImageInfo = &image_infos.back();
    }
}

RenderState Rasterizer::BeginRendering(const GraphicsPipeline* pipeline) {
    attachment_feedback_loop = false;
    const auto& regs = liverpool->regs;
    const auto& key = pipeline->GetGraphicsKey();
    RenderState state;
    trace_clear_mask = 0;
    trace_mrt_mask = key.mrt_mask;
    state.width = instance.GetMaxFramebufferWidth();
    state.height = instance.GetMaxFramebufferHeight();
    state.num_layers = std::numeric_limits<u16>::max();
    state.num_color_attachments = std::bit_width(key.mrt_mask);
    for (auto cb = 0u; cb < state.num_color_attachments; ++cb) {
        auto& [image_id, desc] = cb_descs[cb];
        if (!image_id) {
            state.color_attachments[cb] = {};
            continue;
        }
        auto* image = &texture_cache.GetImage(image_id);
        if (image->binding.needs_rebind) {
            image_id = bound_images.emplace_back(texture_cache.FindImage(desc));
            image = &texture_cache.GetImage(image_id);
        }
        // nhlport stage 16a: tell the upload profiler whether this pass clears / covers the target.
        const VideoCore::UploadProf::Scope prof{
            VideoCore::UploadProf::Role::Colour,
            VideoCore::UploadProf::on &&
                texture_cache.IsMetaCleared(regs.color_buffers[cb].CmaskAddress(),
                                            desc.view_info.range.base.layer),
            regs.num_indices <= 6 && !regs.blend_control[cb].enable};
        texture_cache.UpdateImage(image_id, true);
        runtime.SetBackingSamples(image, key.color_samples[cb]);
        const auto& image_view = texture_cache.FindRenderTarget(image_id, desc);
        const auto slice = image_view.info.range.base.layer;
        const auto mip = image_view.info.range.base.level;

        const auto& col_buf = regs.color_buffers[cb];
        const bool is_clear = texture_cache.IsMetaCleared(col_buf.CmaskAddress(), slice);
        texture_cache.TouchMeta(col_buf.CmaskAddress(), slice, false);

        if (image->binding.is_bound) {
            ASSERT_MSG(!image->binding.force_general,
                       "Having image both as storage and render target is unsupported");
            runtime.FlushBarriers();
            needs_barrier |=
                runtime.Transit(image,
                                instance.IsAttachmentFeedbackLoopLayoutSupported()
                                    ? vk::ImageLayout::eAttachmentFeedbackLoopOptimalEXT
                                    : vk::ImageLayout::eGeneral,
                                vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                vk::AccessFlagBits2::eColorAttachmentWrite |
                                    vk::AccessFlagBits2::eColorAttachmentRead);
            attachment_feedback_loop = true;
        } else {
            needs_barrier |= runtime.Transit(image, vk::ImageLayout::eColorAttachmentOptimal,
                                             vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                             vk::AccessFlagBits2::eColorAttachmentWrite |
                                                 vk::AccessFlagBits2::eColorAttachmentRead,
                                             desc.view_info.range);
        }

        state.width = std::min<u32>(state.width, std::max(image->info.size.width >> mip, 1u));
        state.height = std::min<u32>(state.height, std::max(image->info.size.height >> mip, 1u));
        state.num_layers = std::min<u32>(state.num_layers, image_view.info.range.extent.layers);

        const auto clear_value = is_clear ? ColorClearValue(col_buf) : vk::ClearValue{};
        auto& attachment = state.color_attachments[cb];
        attachment.image_view = *image_view.image_view;
        attachment.image_layout = image->backing->state.layout;
        attachment.clear_value = clear_value.color.uint32;
        attachment.is_clear = is_clear;
        trace_clear_mask |= u32(is_clear) << cb;

        image->usage.render_target = 1u;
    }
    for (u32 cb = state.num_color_attachments; cb < state.color_attachments.size(); ++cb) {
        state.color_attachments[cb] = {};
    }

    if (auto image_id = db_desc.image_id; image_id) {
        auto& desc = db_desc.desc;
        const auto htile_address = regs.depth_htile_data_base.GetAddress();
        const VideoCore::UploadProf::Scope prof{ // nhlport stage 16a
            VideoCore::UploadProf::Role::Depth,
            VideoCore::UploadProf::on &&
                ((regs.depth_render_control.depth_clear_enable && regs.depth_control.depth_enable &&
                  regs.depth_control.depth_write_enable) ||
                 texture_cache.IsMetaCleared(htile_address, desc.view_info.range.base.layer)),
            false};
        const auto& image_view = texture_cache.FindDepthTarget(image_id, desc);
        auto& image = texture_cache.GetImage(image_id);

        const auto slice = image_view.info.range.base.layer;
        const bool is_depth_clear =
            (regs.depth_render_control.depth_clear_enable && regs.depth_control.depth_enable &&
             regs.depth_control.depth_write_enable) ||
            texture_cache.IsMetaCleared(htile_address, slice);
        const bool is_stencil_clear = regs.depth_render_control.stencil_clear_enable;
        texture_cache.TouchMeta(htile_address, slice, false);
        ASSERT(desc.view_info.range.extent.levels == 1 && !image.binding.needs_rebind);

        const bool has_stencil = image.info.props.has_stencil;
        // Stencil writes can be enabled while depth writes are off.
        const bool stencil_write =
            has_stencil && regs.depth_control.stencil_enable && !desc.view_info.is_storage;
        const auto new_layout = desc.view_info.is_storage
                                    ? has_stencil ? vk::ImageLayout::eDepthStencilAttachmentOptimal
                                                  : vk::ImageLayout::eDepthAttachmentOptimal
                                : stencil_write
                                    ? vk::ImageLayout::eDepthReadOnlyStencilAttachmentOptimal
                                : has_stencil ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                                              : vk::ImageLayout::eDepthReadOnlyOptimal;
        needs_barrier |= runtime.Transit(&image, new_layout,
                                         vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                                             vk::PipelineStageFlagBits2::eLateFragmentTests,
                                         vk::AccessFlagBits2::eDepthStencilAttachmentWrite |
                                             vk::AccessFlagBits2::eDepthStencilAttachmentRead,
                                         desc.view_info.range);

        state.width = std::min<u32>(state.width, image.info.size.width);
        state.height = std::min<u32>(state.height, image.info.size.height);
        state.num_layers = std::min<u32>(state.num_layers, image_view.info.range.extent.layers);

        auto& attachment = state.depth_stencil_attachment;
        attachment.image_view = *image_view.image_view;
        attachment.image_layout = image.backing->state.layout;
        attachment.clear_value = {};
        attachment.is_clear = 0;

        trace_clear_mask |= (u32(is_depth_clear) << 8) | (u32(is_stencil_clear) << 9);
        if (regs.depth_buffer.DepthValid()) {
            attachment.clear_value[0] = is_depth_clear ? std::bit_cast<u32>(regs.depth_clear) : 0u;
            attachment.has_depth = true;
            attachment.depth_clear = is_depth_clear;
        }
        if (regs.depth_buffer.StencilValid()) {
            attachment.clear_value[1] = is_stencil_clear ? regs.stencil_clear : 0u;
            attachment.has_stencil = true;
            attachment.stencil_clear = is_stencil_clear;
        }

        image.usage.depth_target = true;
    } else {
        state.depth_stencil_attachment = {};
    }

    if (state.num_layers == std::numeric_limits<u16>::max()) {
        state.num_layers = 1;
    }

    Diag::NoteRenderPass(state.width, state.height, static_cast<bool>(db_desc.image_id));
    if (pass_stats) { // nhlport stage 14a: draws per pass kind (size, depth, colour count)
        u32 num_color = 0;
        for (u32 cb = 0; cb < state.num_color_attachments; ++cb) {
            num_color += state.color_attachments[cb].image_view ? 1u : 0u;
        }
        u32 reg_w = 0, reg_h = 0;
        const bool regs_depth_only = RegsDepthOnly(reg_w, reg_h);
        Diag::NotePassDraw(state.width, state.height, static_cast<bool>(db_desc.image_id),
                           num_color, regs_depth_only, reg_w, reg_h);
        pass_noted = true; // nhlport stage 14c: timer goes to this kind
    }
    return state;
}

void Rasterizer::Resolve() {
    const auto& mrt0_hint = liverpool->last_cb_extent[0];
    const auto& mrt1_hint = liverpool->last_cb_extent[1];
    VideoCore::TextureCache::ImageDesc mrt0_desc{liverpool->regs.color_buffers[0], mrt0_hint};
    VideoCore::TextureCache::ImageDesc mrt1_desc{liverpool->regs.color_buffers[1], mrt1_hint};
    auto& mrt0_image = texture_cache.GetImage(texture_cache.FindImage(mrt0_desc, true));
    auto& mrt1_image = texture_cache.GetImage(texture_cache.FindImage(mrt1_desc, true));

    ScopeMarkerBegin(fmt::format("Resolve:MRT0={:#x}:MRT1={:#x}",
                                 liverpool->regs.color_buffers[0].Address(),
                                 liverpool->regs.color_buffers[1].Address()));
    runtime.ResolveImage(&mrt0_image, &mrt1_image, mrt0_desc.view_info.range,
                         mrt1_desc.view_info.range);
    ScopeMarkerEnd();
}

void Rasterizer::DepthStencilCopy(bool is_depth, bool is_stencil) {
    auto& regs = liverpool->regs;

    auto read_desc = VideoCore::TextureCache::ImageDesc(
        regs.depth_buffer, regs.depth_view, regs.depth_control,
        regs.depth_htile_data_base.GetAddress(), liverpool->last_db_extent, false);
    auto write_desc = VideoCore::TextureCache::ImageDesc(
        regs.depth_buffer, regs.depth_view, regs.depth_control,
        regs.depth_htile_data_base.GetAddress(), liverpool->last_db_extent, true);

    auto& read_image = texture_cache.GetImage(texture_cache.FindImage(read_desc));
    auto& write_image = texture_cache.GetImage(texture_cache.FindImage(write_desc));

    VideoCore::SubresourceRange sub_range;
    sub_range.base.layer = liverpool->regs.depth_view.slice_start;
    sub_range.extent.layers = liverpool->regs.depth_view.NumSlices() - sub_range.base.layer;

    ScopeMarkerBegin(fmt::format(
        "DepthStencilCopy:DR={:#x}:SR={:#x}:DW={:#x}:SW={:#x}", regs.depth_buffer.DepthAddress(),
        regs.depth_buffer.StencilAddress(), regs.depth_buffer.DepthWriteAddress(),
        regs.depth_buffer.StencilWriteAddress()));

    runtime.CopyDepthStencil(&read_image, &write_image, sub_range);

    ScopeMarkerEnd();
}

void Rasterizer::FillBuffer(VAddr address, u32 num_bytes, u32 value, bool is_gds) {
    ASSERT_MSG(address % 4 == 0 && num_bytes % 4 == 0,
               "FillBuffer address and size must be a multiple of 4 bytes");
    if (!is_gds) {
        const bool meta_hit = texture_cache.ClearMeta(address);
        if (meta_hit && VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
            VideoCore::Perf::DrawLog(fmt::format("meta-fill f{} @ {:#x} size {:#x} value {:#x}",
                                                 VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed),
                                                 address, num_bytes, value));
        }
        if (!buffer_cache.IsRegionGpuModified(address, num_bytes)) {
            u32* buffer = std::bit_cast<u32*>(address);
            std::fill(buffer, buffer + (num_bytes / sizeof(u32)), value);
            return;
        }
    }
    if (is_gds && VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
        VideoCore::Perf::DrawLog(fmt::format("gds-fill f{} off {:#x} size {} value {:#x}",
                                             VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed),
                                             address, num_bytes, value));
    }
    const auto [buffer, offset] = [&] -> std::pair<const VideoCore::Buffer*, u64> {
        if (is_gds) {
            return {buffer_cache.GetGdsBuffer(), address};
        }
        return buffer_cache.ObtainBuffer(address, num_bytes, true);
    }();
    runtime.FillBuffer(buffer, offset, num_bytes, value);
}

void Rasterizer::InlineData(VAddr address, const void* data, u32 num_bytes) {
    // nhlport: WRITE_DATA (fences, counters) used to be a plain store through the protected
    // guest view. NHL 24 keeps those labels in pages that also hold GPU-written buffers, so each
    // store faulted and forced a full GPU drain to read the page back (1.7-3 per frame). Write
    // through the backing view and keep the buffer cache coherent explicitly instead. Set
    // NHLPORT_WRITEDATA_FAULT=1 to restore the old behaviour.
    static const bool use_backing = [] {
        const char* env = std::getenv("NHLPORT_WRITEDATA_FAULT");
        return !(env && env[0] == '1');
    }();
    if (use_backing && buffer_cache.InlineData(address, data, num_bytes)) {
        // The backing write never faults, so images covering the range would keep their old
        // contents (NHL 24 fills its 256x256 R8 glyph pages with WRITE_DATA: garbled text).
        // Mark them CPU-dirty exactly like the page-fault path does.
        texture_cache.InvalidateMemory(address, num_bytes, true);
        return;
    }
    std::memcpy(std::bit_cast<void*>(address), data, num_bytes);
}

void Rasterizer::CopyBuffer(VAddr dst, VAddr src, u32 num_bytes, bool dst_gds, bool src_gds) {
    if ((dst_gds || src_gds) && VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
        VideoCore::Perf::DrawLog(fmt::format("gds-copy f{} {} {:#x} -> {} {:#x} size {}",
                                             VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed),
                                             src_gds ? "gds" : "mem", src, dst_gds ? "gds" : "mem", dst,
                                             num_bytes));
    }
    if (!dst_gds && !buffer_cache.IsRegionGpuModified(dst, num_bytes)) {
        if (!src_gds && !buffer_cache.IsRegionGpuModified(src, num_bytes) &&
            !texture_cache.FindImageFromRange(src, num_bytes)) {
            // Both buffers were not transferred to GPU yet. Can safely copy in host memory.
            std::memcpy(std::bit_cast<void*>(dst), std::bit_cast<void*>(src), num_bytes);
            return;
        }
    }
    VideoCore::Perf::inval_source = "copy-buffer";
    texture_cache.InvalidateMemoryFromGPU(dst, num_bytes);
    const auto* gds_buffer = buffer_cache.GetGdsBuffer();
    const auto [src_buffer, src_offset] = [&] -> std::pair<const VideoCore::Buffer*, u64> {
        if (src_gds) {
            return {gds_buffer, src};
        }
        return buffer_cache.ObtainBuffer(src, num_bytes, false, true);
    }();
    const auto [dst_buffer, dst_offset] = [&] -> std::pair<const VideoCore::Buffer*, u64> {
        if (dst_gds) {
            return {gds_buffer, dst};
        }
        return buffer_cache.ObtainBuffer(dst, num_bytes, true, true);
    }();
    const vk::BufferCopy copy = {
        .srcOffset = src_offset,
        .dstOffset = dst_offset,
        .size = num_bytes,
    };
    runtime.CopyBuffer(src_buffer, dst_buffer, std::span{&copy, 1});
}

u32 Rasterizer::ReadDataFromGds(u32 gds_offset) {
    auto* gds_buf = buffer_cache.GetGdsBuffer();
    u32 value;
    std::memcpy(&value, gds_buf->mapped_data.data() + gds_offset, sizeof(u32));
    return value;
}

bool Rasterizer::InvalidateMemory(VAddr addr, u64 size, bool assume_locks) {
    if (!IsMapped(addr, size)) {
        // Not GPU mapped memory, can skip invalidation logic entirely.
        return false;
    }
    buffer_cache.InvalidateMemory(addr, size, assume_locks);
    texture_cache.InvalidateMemory(addr, size);
    return true;
}

bool Rasterizer::ReadMemory(VAddr addr, u64 size, bool assume_locks) {
    if (!IsMapped(addr, size)) {
        // Not GPU mapped memory, can skip invalidation logic entirely.
        return false;
    }
    buffer_cache.ReadMemory(addr, size, false, assume_locks);
    return true;
}

bool Rasterizer::IsMapped(VAddr addr, u64 size) {
    if (size == 0) {
        // There is no memory, so not mapped.
        return false;
    }
    if (static_cast<u64>(addr) > std::numeric_limits<u64>::max() - size) {
        // Memory range wrapped the address space, cannot be mapped.
        return false;
    }
    const auto range = decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);

    Common::RecursiveSharedLock lock{mapped_ranges_mutex};
    return boost::icl::contains(mapped_ranges, range);
}

void Rasterizer::MapMemory(VAddr addr, u64 size) {
    {
        std::scoped_lock lock{mapped_ranges_mutex};
        mapped_ranges += decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);
    }
}

void Rasterizer::RegisterMemory(VAddr addr, u64 size) {
    page_manager.OnGpuMap(addr, size);
}

void Rasterizer::UnmapMemory(VAddr addr, u64 size) {
    buffer_cache.InvalidateMemory(addr, size);
    // Freeing images mutates texture cache state owned by the GPU thread, so a guest thread hands
    // the free to it and waits (upstream v0.9.3b). nhlport: only when an image overlaps the range;
    // most unmaps (league creation does thousands) hold no images and skip the round trip.
    Diag::C::unmap_calls.fetch_add(1, std::memory_order_relaxed);
    if (std::this_thread::get_id() == GetGpuCommandProcessorThread()) {
        texture_cache.UnmapMemory(addr, size);
    } else if (texture_cache.HasImageInRegion(addr, size)) {
        const auto t0 = std::chrono::steady_clock::now();
        liverpool->SendCommand<true>([this, addr, size] { texture_cache.UnmapMemory(addr, size); });
        const u64 ns = u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                               std::chrono::steady_clock::now() - t0)
                               .count());
        Diag::C::unmap_synced.fetch_add(1, std::memory_order_relaxed);
        Diag::C::unmap_wait_ns.fetch_add(ns, std::memory_order_relaxed);
    } else {
        Diag::C::unmap_skipped.fetch_add(1, std::memory_order_relaxed);
    }
    {
        std::scoped_lock lock{mapped_ranges_mutex};
        mapped_ranges -= decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);
    }
}

void Rasterizer::UpdateDynamicState(const GraphicsPipeline* pipeline, const bool is_indexed,
                                    RecordedDraw* rec) const {
    UpdateViewportScissorState();
    UpdateDepthStencilState();
    UpdatePrimitiveState(is_indexed);
    UpdateRasterizationState();
    UpdateColorBlendingState(pipeline);

    auto& dynamic_state = scheduler.GetDynamicState();
    if (rec) {
        // The recorder commits the copy; here the flags are cleared as if it was committed.
        rec->dynamic = dynamic_state;
        dynamic_state.MarkCommitted(instance);
        return;
    }
    dynamic_state.Commit(instance, scheduler.CommandBuffer());
}

void Rasterizer::UpdateViewportScissorState() const {
    const auto& regs = liverpool->regs;

    const auto combined_scissor_value_tl = [](s16 scr, s16 win, s16 gen, s16 win_offset) {
        return std::max({scr, s16(win + win_offset), s16(gen + win_offset)});
    };
    const auto combined_scissor_value_br = [](s16 scr, s16 win, s16 gen, s16 win_offset) {
        return std::min({scr, s16(win + win_offset), s16(gen + win_offset)});
    };
    const bool enable_offset = !regs.window_scissor.window_offset_disable;

    AmdGpu::Scissor scsr{};
    scsr.top_left_x = combined_scissor_value_tl(
        regs.screen_scissor.top_left_x, s16(regs.window_scissor.top_left_x),
        s16(regs.generic_scissor.top_left_x),
        enable_offset ? regs.window_offset.window_x_offset : 0);
    scsr.top_left_y = combined_scissor_value_tl(
        regs.screen_scissor.top_left_y, s16(regs.window_scissor.top_left_y),
        s16(regs.generic_scissor.top_left_y),
        enable_offset ? regs.window_offset.window_y_offset : 0);
    scsr.bottom_right_x = combined_scissor_value_br(
        regs.screen_scissor.bottom_right_x, regs.window_scissor.bottom_right_x,
        regs.generic_scissor.bottom_right_x,
        enable_offset ? regs.window_offset.window_x_offset : 0);
    scsr.bottom_right_y = combined_scissor_value_br(
        regs.screen_scissor.bottom_right_y, regs.window_scissor.bottom_right_y,
        regs.generic_scissor.bottom_right_y,
        enable_offset ? regs.window_offset.window_y_offset : 0);

    boost::container::static_vector<vk::Viewport, AmdGpu::NUM_VIEWPORTS> viewports;
    boost::container::static_vector<vk::Rect2D, AmdGpu::NUM_VIEWPORTS> scissors;

    if (regs.polygon_control.enable_window_offset &&
        (regs.window_offset.window_x_offset != 0 || regs.window_offset.window_y_offset != 0)) {
        LOG_ERROR(Render_Vulkan,
                  "PA_SU_SC_MODE_CNTL.VTX_WINDOW_OFFSET_ENABLE support is not yet implemented.");
    }

    const auto& vp_ctl = regs.viewport_control;
    for (u32 i = 0; i < AmdGpu::NUM_VIEWPORTS; i++) {
        const auto& vp = regs.viewports[i];
        const auto& vp_d = regs.viewport_depths[i];
        if (vp.xscale == 0) {
            continue;
        }

        const auto zoffset = vp_ctl.zoffset_enable ? vp.zoffset : 0.f;
        const auto zscale = vp_ctl.zscale_enable ? vp.zscale : 1.f;

        vk::Viewport viewport{};

        // https://gitlab.freedesktop.org/mesa/mesa/-/blob/209a0ed/src/amd/vulkan/radv_pipeline_graphics.c#L688-689
        // https://gitlab.freedesktop.org/mesa/mesa/-/blob/209a0ed/src/amd/vulkan/radv_cmd_buffer.c#L3103-3109
        // When the clip space is ranged [-1...1], the zoffset is centered.
        // By reversing the above viewport calculations, we get the following:
        if (regs.clipper_control.clip_space == AmdGpu::ClipSpace::MinusWToW) {
            viewport.minDepth = zoffset - zscale;
            viewport.maxDepth = zoffset + zscale;
        } else {
            viewport.minDepth = zoffset;
            viewport.maxDepth = zoffset + zscale;
        }

        if (!instance.IsDepthRangeUnrestrictedSupported()) {
            // Unrestricted depth range not supported by device. Restrict to valid range.
            viewport.minDepth = std::max(viewport.minDepth, 0.f);
            viewport.maxDepth = std::min(viewport.maxDepth, 1.f);
        }

        if (regs.IsClipDisabled()) {
            // In case if clipping is disabled we patch the shader to convert vertex position
            // from screen space coordinates to NDC by defining a render space as full hardware
            // window range [0..16383, 0..16383] and setting the viewport to its size.
            viewport.x = 0.f;
            viewport.y = 0.f;
            viewport.width = float(std::min<u32>(instance.GetMaxViewportWidth(), 16_KB));
            viewport.height = float(std::min<u32>(instance.GetMaxViewportHeight(), 16_KB));
        } else {
            const auto xoffset = vp_ctl.xoffset_enable ? vp.xoffset : 0.f;
            const auto xscale = vp_ctl.xscale_enable ? vp.xscale : 1.f;
            const auto yoffset = vp_ctl.yoffset_enable ? vp.yoffset : 0.f;
            const auto yscale = vp_ctl.yscale_enable ? vp.yscale : 1.f;

            viewport.x = xoffset - xscale;
            viewport.y = yoffset - yscale;
            viewport.width = xscale * 2.0f;
            viewport.height = yscale * 2.0f;
        }

        viewports.push_back(viewport);

        auto vp_scsr = scsr;
        if (regs.mode_control.vport_scissor_enable) {
            vp_scsr.top_left_x =
                std::max(vp_scsr.top_left_x, s16(regs.viewport_scissors[i].top_left_x));
            vp_scsr.top_left_y =
                std::max(vp_scsr.top_left_y, s16(regs.viewport_scissors[i].top_left_y));
            vp_scsr.bottom_right_x = std::min(AmdGpu::Scissor::Clamp(vp_scsr.bottom_right_x),
                                              regs.viewport_scissors[i].bottom_right_x);
            vp_scsr.bottom_right_y = std::min(AmdGpu::Scissor::Clamp(vp_scsr.bottom_right_y),
                                              regs.viewport_scissors[i].bottom_right_y);
        }
        scissors.push_back({
            .offset = {vp_scsr.top_left_x, vp_scsr.top_left_y},
            .extent = {vp_scsr.GetWidth(), vp_scsr.GetHeight()},
        });
    }

    if (viewports.empty()) {
        // Vulkan requires providing at least one viewport.
        constexpr vk::Viewport empty_viewport = {
            .x = -1.0f,
            .y = -1.0f,
            .width = 1.0f,
            .height = 1.0f,
            .minDepth = 0.0f,
            .maxDepth = 1.0f,
        };
        constexpr vk::Rect2D empty_scissor = {
            .offset = {0, 0},
            .extent = {1, 1},
        };
        viewports.push_back(empty_viewport);
        scissors.push_back(empty_scissor);
    }

    auto& dynamic_state = scheduler.GetDynamicState();
    dynamic_state.SetViewports(viewports);
    dynamic_state.SetScissors(scissors);
}

void Rasterizer::UpdateDepthStencilState() const {
    const auto& regs = liverpool->regs;
    auto& dynamic_state = scheduler.GetDynamicState();

    const auto depth_test_enabled =
        regs.depth_control.depth_enable && regs.depth_buffer.DepthValid();
    dynamic_state.SetDepthTestEnabled(depth_test_enabled);
    if (depth_test_enabled) {
        dynamic_state.SetDepthWriteEnabled(regs.depth_control.depth_write_enable &&
                                           !regs.depth_render_control.depth_clear_enable);
        dynamic_state.SetDepthCompareOp(LiverpoolToVK::CompareOp(regs.depth_control.depth_func));
    }

    const auto depth_bounds_test_enabled = regs.depth_control.depth_bounds_enable;
    dynamic_state.SetDepthBoundsTestEnabled(depth_bounds_test_enabled);
    if (depth_bounds_test_enabled) {
        dynamic_state.SetDepthBounds(regs.depth_bounds_min, regs.depth_bounds_max);
    }

    const auto depth_bias_enabled = regs.polygon_control.NeedsBias();
    dynamic_state.SetDepthBiasEnabled(depth_bias_enabled);
    if (depth_bias_enabled) {
        const bool front = regs.polygon_control.enable_polygon_offset_front;
        dynamic_state.SetDepthBias(
            front ? regs.poly_offset.front_offset : regs.poly_offset.back_offset,
            regs.poly_offset.depth_bias,
            (front ? regs.poly_offset.front_scale : regs.poly_offset.back_scale) / 16.f);
    }

    const auto stencil_test_enabled =
        regs.depth_control.stencil_enable && regs.depth_buffer.StencilValid();
    dynamic_state.SetStencilTestEnabled(stencil_test_enabled);
    if (stencil_test_enabled) {
        const StencilOps front_ops{
            .fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_fail_front),
            .pass_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zpass_front),
            .depth_fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zfail_front),
            .compare_op = LiverpoolToVK::CompareOp(regs.depth_control.stencil_ref_func),
        };
        const StencilOps back_ops = regs.depth_control.backface_enable ? StencilOps{
            .fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_fail_back),
            .pass_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zpass_back),
            .depth_fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zfail_back),
            .compare_op = LiverpoolToVK::CompareOp(regs.depth_control.stencil_bf_func),
        } : front_ops;
        dynamic_state.SetStencilOps(front_ops, back_ops);

        const bool stencil_clear = regs.depth_render_control.stencil_clear_enable;
        const auto front = regs.stencil_ref_front;
        const auto back =
            regs.depth_control.backface_enable ? regs.stencil_ref_back : regs.stencil_ref_front;
        // GCN REPLACE_OP writes DB_STENCILREFMASK.STENCILOPVAL, so a face whose stencil ops
        // include ReplaceOp takes its Vulkan reference from op_val.
        const auto& sc = regs.stencil_control;
        const auto uses_op_val = [](AmdGpu::StencilFunc fail, AmdGpu::StencilFunc zpass,
                                    AmdGpu::StencilFunc zfail) {
            return fail == AmdGpu::StencilFunc::ReplaceOp ||
                   zpass == AmdGpu::StencilFunc::ReplaceOp ||
                   zfail == AmdGpu::StencilFunc::ReplaceOp;
        };
        const bool front_op =
            uses_op_val(sc.stencil_fail_front, sc.stencil_zpass_front, sc.stencil_zfail_front);
        const bool back_op =
            regs.depth_control.backface_enable
                ? uses_op_val(sc.stencil_fail_back, sc.stencil_zpass_back, sc.stencil_zfail_back)
                : front_op;
        const auto ref_conflict = [](AmdGpu::CompareFunc func, const AmdGpu::StencilRefMask& ref) {
            return func != AmdGpu::CompareFunc::Always && func != AmdGpu::CompareFunc::Never &&
                   ref.stencil_test_val != ref.stencil_op_val;
        };
        if ((front_op && ref_conflict(regs.depth_control.stencil_ref_func, front)) ||
            (back_op && regs.depth_control.backface_enable &&
             ref_conflict(regs.depth_control.stencil_bf_func, back))) {
            LOG_WARNING(Render_Vulkan, "Stencil test requires test_val while ReplaceOp requires "
                                       "op_val; the stencil test will use op_val");
        }
        dynamic_state.SetStencilReferences(front_op ? front.stencil_op_val : front.stencil_test_val,
                                           back_op ? back.stencil_op_val : back.stencil_test_val);
        dynamic_state.SetStencilWriteMasks(!stencil_clear ? front.stencil_write_mask : 0U,
                                           !stencil_clear ? back.stencil_write_mask : 0U);
        dynamic_state.SetStencilCompareMasks(front.stencil_mask, back.stencil_mask);
    }
}

void Rasterizer::UpdatePrimitiveState(const bool is_indexed) const {
    const auto& regs = liverpool->regs;
    auto& dynamic_state = scheduler.GetDynamicState();

    const auto is_list_topology = [](const AmdGpu::PrimitiveType type) {
        const auto topology = LiverpoolToVK::PrimitiveType(type);
        return topology == vk::PrimitiveTopology::ePointList ||
               topology == vk::PrimitiveTopology::eLineList ||
               topology == vk::PrimitiveTopology::eTriangleList ||
               topology == vk::PrimitiveTopology::eLineListWithAdjacency ||
               topology == vk::PrimitiveTopology::eTriangleListWithAdjacency;
    };
    const auto is_patch_list_topology = [](const AmdGpu::PrimitiveType type) {
        // Quad and rect lists are emulated using tessellation.
        return type == AmdGpu::PrimitiveType::PatchPrimitive ||
               type == AmdGpu::PrimitiveType::QuadList || type == AmdGpu::PrimitiveType::RectList;
    };

    const auto prim_restart =
        (regs.enable_primitive_restart & 1) != 0 &&
        (instance.IsListRestartSupported() || !is_list_topology(regs.primitive_type)) &&
        (instance.IsPatchListRestartSupported() || !is_patch_list_topology(regs.primitive_type));
    ASSERT_MSG(!is_indexed || !prim_restart || regs.primitive_restart_index == 0xFFFF ||
                   regs.primitive_restart_index == 0xFFFFFFFF,
               "Primitive restart index other than -1 is not supported yet");

    const auto cull_mode = LiverpoolToVK::IsPrimitiveCulled(regs.primitive_type)
                               ? LiverpoolToVK::CullMode(regs.polygon_control.CullingMode())
                               : vk::CullModeFlagBits::eNone;
    const auto front_face = LiverpoolToVK::FrontFace(regs.polygon_control.front_face);

    dynamic_state.SetPrimitiveRestartEnabled(prim_restart);
    dynamic_state.SetRasterizerDiscardEnabled(regs.clipper_control.dx_rasterization_kill);
    dynamic_state.SetCullMode(cull_mode);
    dynamic_state.SetFrontFace(front_face);
}

void Rasterizer::UpdateRasterizationState() const {
    const auto& regs = liverpool->regs;
    auto& dynamic_state = scheduler.GetDynamicState();
    dynamic_state.SetLineWidth(regs.line_control.Width());
}

void Rasterizer::UpdateColorBlendingState(const GraphicsPipeline* pipeline) const {
    const auto& regs = liverpool->regs;
    auto& dynamic_state = scheduler.GetDynamicState();
    dynamic_state.SetBlendConstants(regs.blend_constants);
    dynamic_state.SetColorWriteMasks(pipeline->GetGraphicsKey().write_masks);
    dynamic_state.SetAttachmentFeedbackLoopEnabled(attachment_feedback_loop);
}

void Rasterizer::ScopeMarkerBegin(const std::string_view& str, bool from_guest) {
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.beginDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
        .pLabelName = str.data(),
    });
}

void Rasterizer::ScopeMarkerEnd(bool from_guest) {
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.endDebugUtilsLabelEXT();
}

void Rasterizer::ScopedMarkerInsert(const std::string_view& str, bool from_guest) {
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.insertDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
        .pLabelName = str.data(),
    });
}

void Rasterizer::ScopedMarkerInsertColor(const std::string_view& str, const u32 color,
                                         bool from_guest) {
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.insertDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
        .pLabelName = str.data(),
        .color = std::array<f32, 4>(
            {(f32)((color >> 16) & 0xff) / 255.0f, (f32)((color >> 8) & 0xff) / 255.0f,
             (f32)(color & 0xff) / 255.0f, (f32)((color >> 24) & 0xff) / 255.0f})});
}

std::thread::id Rasterizer::GetGpuCommandProcessorThread() {
    return liverpool->GetGpuCommandProcessorThread();
}

#ifdef __linux__
u32 Rasterizer::GetGpuCommandProcessorThreadId() {
    return liverpool->GetGpuCommandProcessorThreadId();
}
#endif

// ---------------------------------------------------------------------------------------------
// nhlport stage 15: pass inspector (NHLPORT_PASS_INSPECT=1). GPU thread only. A "pass" is a run
// of draws with the same render targets (or a run of dispatches); pass numbers restart every
// GPU frame. See pass_inspector.h and BUILD_NOTES stage 15.

void Rasterizer::InspectCheckFiles(bool force) {
    auto& st = *inspect;
    const auto now = std::chrono::steady_clock::now();
    if (!force && now < st.next_check) {
        return;
    }
    st.next_check = now + std::chrono::seconds(1);
    std::error_code ec;
    if (std::filesystem::exists(st.trigger_path, ec)) {
        std::filesystem::remove(st.trigger_path, ec);
        Diag::Event("pass-dump", "dump_frame.txt found: frame dump requested");
        Diag::RequestPassDump();
    }
    const auto mtime = std::filesystem::last_write_time(st.toggles_path, ec);
    if (ec) {
        if (!st.rules.empty()) {
            st.rules.clear();
            inspect_rules = false;
            Diag::Event("pass-toggles", "pass_toggles.txt is gone: all toggle rules off");
        }
        st.toggles_seen = false;
        return;
    }
    if (st.toggles_seen && mtime == st.toggles_mtime) {
        return;
    }
    st.toggles_seen = true;
    st.toggles_mtime = mtime;
    std::ifstream in(st.toggles_path);
    std::vector<PassInspect::Rule> rules;
    std::string errors;
    std::string line;
    u32 line_no = 0;
    while (std::getline(in, line)) {
        ++line_no;
        const auto first = line.find_first_not_of(" \t\r");
        if (first == std::string::npos || line[first] == '#') {
            continue;
        }
        PassInspect::Rule r;
        std::string err;
        if (!PassInspect::ParseRule(line, r, err)) {
            errors += fmt::format(" line {}: {};", line_no, err);
            continue;
        }
        if (rules.size() == 16) {
            errors += fmt::format(" line {}: more than 16 rules, ignored;", line_no);
            continue;
        }
        for (const auto& old : st.rules) { // keep the counters of rules that stay
            if (old.text == r.text) {
                r.hits_total = old.hits_total;
            }
        }
        rules.push_back(std::move(r));
    }
    st.rules = std::move(rules);
    inspect_rules = !st.rules.empty();
    std::string list;
    for (const auto& r : st.rules) {
        list += fmt::format("{}'{}'", list.empty() ? "" : ", ", r.text);
    }
    Diag::Event("pass-toggles",
                fmt::format("pass_toggles.txt loaded (gpu frame {}): {} rule(s){}{}{}",
                            VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed),
                            st.rules.size(), list.empty() ? "" : ": ", list,
                            errors.empty() ? "" : " | NOT USED:" + errors));
}

void Rasterizer::InspectNewFrame(u64 frame) {
    auto& st = *inspect;
    InspectClosePass();
    if (st.dump_frame != ~u64{0} && st.dump_frame == st.frame) {
        Diag::Event("pass-dump", fmt::format("frame dump done: gpu frame {}, {} images queued "
                                             "({} skipped) -> {}",
                                             st.dump_frame, st.dump_images, st.dump_skipped,
                                             st.dump_dir.string()));
        st.dump_frame = ~u64{0};
    }
    if (st.prev_sampled && !st.prev.empty()) {
        InspectWriteFrame(st.prev, st.prev_frame, st.cur); // its next frame is complete now
    }
    st.prev = std::move(st.cur);
    st.prev_frame = st.frame;
    st.prev_sampled = st.cur_sampled;
    st.cur.clear();
    st.frame = frame;
    st.open = false;
    st.sig = 0;
    const auto now = std::chrono::steady_clock::now();
    st.cur_sampled = false;
    if (now >= st.next_sample) {
        st.cur_sampled = true;
        st.next_sample = now + std::chrono::seconds(st.graph_secs);
    }
    InspectCheckFiles(false);
    if (Diag::ConsumePassDumpRequest() && st.dump_frame == ~u64{0}) {
        st.dump_frame = frame;
        st.cur_sampled = true;
        st.dump_images = 0;
        st.dump_skipped = 0;
        st.dump_dir = st.log_dir / fmt::format("passdump_f{}", frame);
        std::error_code ec;
        std::filesystem::create_directories(st.dump_dir, ec);
        Diag::Event("pass-dump",
                    fmt::format("dumping every pass image of gpu frame {} to {} (the game stalls "
                                "for a few seconds; rows for this frame go to "
                                "nhl24_passgraph.csv)",
                                frame, st.dump_dir.string()));
    }
    if (inspect_rules && now >= st.next_status) {
        const u64 frames = std::max<u64>(frame - st.status_frame, 1);
        for (auto& r : st.rules) {
            Diag::Event("pass-toggles",
                        fmt::format("'{}': {} draws skipped in the last {} frames (~{:.0f}/frame), "
                                    "{} in total",
                                    r.text, r.hits_window, frames,
                                    double(r.hits_window) / double(frames), r.hits_total));
            r.hits_window = 0;
        }
        st.status_frame = frame;
        st.next_status = now + std::chrono::seconds(10);
    }
    if (st.writers.size() > 8192) {
        std::erase_if(st.writers, [&](const auto& kv) { return kv.second.frame + 2 < frame; });
    }
}

void Rasterizer::InspectClosePass() {
    auto& st = *inspect;
    if (!st.open) {
        return;
    }
    st.open = false;
    if (st.dump_frame == st.frame && !st.cur.empty()) {
        InspectDumpPass(st.cur.back());
    }
}

void Rasterizer::InspectBeginDraw(const GraphicsPipeline* pipeline) {
    auto& st = *inspect;
    const u64 frame = VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed);
    if (frame != st.frame) {
        InspectNewFrame(frame);
    }
    const auto& key = pipeline->GetGraphicsKey();
    const u32 ncb = std::min<u32>(std::bit_width(key.mrt_mask), AmdGpu::NUM_COLOR_BUFFERS);
    u64 sig = 0xcbf29ce484222325ull;
    const auto mix = [&](u64 v) { sig = (sig ^ v) * 0x100000001b3ull; };
    for (u32 cb = 0; cb < ncb; ++cb) {
        if (const auto id = cb_descs[cb].image_id) {
            mix((u64(cb) << 40) | (u64(id.index) + 1));
        }
    }
    if (const auto id = db_desc.image_id) {
        mix((u64(0xD) << 40) | (u64(id.index) + 1));
    }
    if (!st.open || st.cur.empty() || st.cur.back().kind == 'C' || sig != st.sig) {
        InspectClosePass();
        if (st.cur.size() >= 4096) { // runaway guard: keep counting into the last pass
            st.open = true;
            st.sig = sig;
            ++st.cur.back().draws;
            return;
        }
        const auto& regs = liverpool->regs;
        PassInspect::PassRec rec;
        rec.index = u32(st.cur.size());
        rec.skipped = st.pending_skipped;
        st.pending_skipped = 0;
        rec.vs = regs.vs_program.Address<u64>();
        rec.ps = regs.ps_program.Address<u64>();
        u32 w = ~0u, h = ~0u;
        s32 first_cb = -1;
        const auto add = [&](VideoCore::ImageId id, u8 slot) {
            auto& image = texture_cache.GetImage(id);
            const auto& info = image.info;
            rec.targets.push_back({info.guest_address, info.guest_size, info.size.width,
                                   info.size.height, info.pixel_format, slot == 8, id.index,
                                   slot});
            w = std::min(w, info.size.width);
            h = std::min(h, info.size.height);
            st.writers[info.guest_address] = {frame, rec.index, std::max(info.guest_size, 1u)};
        };
        for (u32 cb = 0; cb < ncb; ++cb) {
            if (const auto id = cb_descs[cb].image_id) {
                add(id, u8(cb));
                ++rec.ncolor;
                if (first_cb < 0) {
                    first_cb = s32(cb);
                }
            }
        }
        if (const auto id = db_desc.image_id) {
            add(id, 8);
            rec.depth = true;
        }
        rec.w = w == ~0u ? 0 : w;
        rec.h = h == ~0u ? 0 : h;
        rec.kind = (rec.ncolor == 0 && rec.depth) ? 'D' : 'R';
        if (rec.kind == 'D') {
            RegsDepthOnly(rec.reg_w, rec.reg_h);
        } else if (first_cb >= 0) {
            rec.reg_w = regs.color_buffers[first_cb].Pitch();
            rec.reg_h = regs.color_buffers[first_cb].Height();
        }
        rec.label = rec.targets.empty()
                        ? std::string{"no targets"}
                        : PassInspect::GuessLabel(rec.kind, rec.w, rec.h, rec.ncolor, rec.depth);
        st.cur.push_back(std::move(rec));
        st.open = true;
        st.sig = sig;
    }
    ++st.cur.back().draws;
}

void Rasterizer::InspectBeginCompute() {
    auto& st = *inspect;
    const u64 frame = VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed);
    if (frame != st.frame) {
        InspectNewFrame(frame);
    }
    if (!st.open || st.cur.empty() || st.cur.back().kind != 'C') {
        InspectClosePass();
        if (st.cur.size() >= 4096) {
            st.open = true;
            ++st.cur.back().draws;
            return;
        }
        PassInspect::PassRec rec;
        rec.index = u32(st.cur.size());
        rec.kind = 'C';
        rec.skipped = st.pending_skipped;
        st.pending_skipped = 0;
        rec.vs = last_dispatch_hash; // shader hash of the first dispatch (direct dispatches)
        rec.label = "compute";
        st.cur.push_back(std::move(rec));
        st.open = true;
        st.sig = 1;
    }
    ++st.cur.back().draws;
}

void Rasterizer::InspectImage(VideoCore::ImageId image_id, bool written) {
    auto& st = *inspect;
    if (!st.open || st.cur.empty() || !image_id) {
        return;
    }
    auto& pass = st.cur.back();
    auto& image = texture_cache.GetImage(image_id);
    const u64 addr = image.info.guest_address;
    if (written) { // storage write: this pass is the image's writer from now on
        const bool known = std::any_of(pass.targets.begin(), pass.targets.end(),
                                       [&](const auto& t) { return t.addr == addr; });
        if (!known && pass.targets.size() < 32) {
            const auto& info = image.info;
            pass.targets.push_back({addr, info.guest_size, info.size.width, info.size.height,
                                    info.pixel_format, false, image_id.index, 9});
            if (pass.kind == 'C' && pass.w == 0) {
                pass.w = info.size.width;
                pass.h = info.size.height;
            }
        }
        st.writers[addr] = {st.frame, pass.index, std::max(image.info.guest_size, 1u)};
        return;
    }
    auto it = st.writers.upper_bound(addr);
    if (it == st.writers.begin()) {
        ++pass.static_reads;
        return;
    }
    --it;
    const auto& w = it->second;
    if (addr >= it->first + w.size) {
        ++pass.static_reads;
        return;
    }
    if (w.frame == st.frame) {
        if (w.pass == pass.index || w.pass >= st.cur.size()) {
            return; // feedback read of its own target
        }
        PassInspect::AddUnique(pass.reads, w.pass);
        PassInspect::AddUnique(st.cur[w.pass].read_by, pass.index);
    } else if (w.frame == st.prev_frame && w.pass < st.prev.size()) {
        PassInspect::AddUnique(pass.reads, w.pass | PassInspect::kOtherFrame);
        PassInspect::AddUnique(st.prev[w.pass].read_by, pass.index | PassInspect::kOtherFrame);
    } else {
        ++pass.static_reads;
    }
}

bool Rasterizer::InspectRuleSkip(bool depth_only, u32 reg_w, u32 reg_h) {
    auto& st = *inspect;
    const auto& regs = liverpool->regs;
    std::array<u32, 2> sw{}, sh{};
    u32 n = 0;
    if (depth_only) {
        sw[n] = reg_w, sh[n++] = reg_h;
        if (const auto& hint = liverpool->last_db_extent; hint.Valid()) {
            sw[n] = hint.width, sh[n++] = hint.height;
        }
    } else {
        if (regs.color_control.mode != AmdGpu::ColorControl::OperationMode::Normal) {
            return false;
        }
        s32 first = -1;
        for (u32 cb = 0; cb < AmdGpu::NUM_COLOR_BUFFERS; ++cb) {
            if (regs.color_buffers[cb] && regs.color_target_mask.GetMask(cb) != 0 &&
                regs.color_shader_mask.GetMask(cb) != 0) {
                first = s32(cb);
                break;
            }
        }
        if (first < 0) {
            return false;
        }
        const auto& col = regs.color_buffers[first];
        sw[n] = col.Pitch(), sh[n++] = col.Height();
        if (const auto& hint = liverpool->last_cb_extent[first]; hint.Valid()) {
            sw[n] = hint.width, sh[n++] = hint.height;
        }
    }
    const u64 vs = regs.vs_program.Address<u64>();
    const u64 ps = regs.ps_program.Address<u64>();
    PassInspect::Rule* hit = nullptr;
    for (auto& r : st.rules) {
        if ((r.kind == PassInspect::Rule::Kind::Depth && !depth_only) ||
            (r.kind == PassInspect::Rule::Kind::Colour && depth_only)) {
            continue;
        }
        if ((r.vs && r.vs != vs) || (r.ps && r.ps != ps)) {
            continue;
        }
        if (r.has_size) {
            bool m = false;
            for (u32 i = 0; i < n; ++i) {
                m |= r.MatchSize(sw[i], sh[i]);
            }
            if (!m) {
                continue;
            }
        }
        hit = &r;
        break;
    }
    if (!hit) {
        return false;
    }
    // Keep the draws that carry a clear, so a skipped target is cleared instead of stale.
    const bool depth_bound = (regs.depth_control.depth_enable && regs.depth_buffer.DepthValid()) ||
                             (regs.depth_control.stencil_enable && regs.depth_buffer.StencilValid());
    if (depth_bound) {
        const bool reg_clear = (regs.depth_render_control.depth_clear_enable &&
                                regs.depth_control.depth_write_enable) ||
                               regs.depth_render_control.stencil_clear_enable;
        if (reg_clear || texture_cache.IsMetaCleared(regs.depth_htile_data_base.GetAddress(),
                                                     regs.depth_view.slice_start)) {
            return false;
        }
    }
    if (!depth_only) {
        for (u32 cb = 0; cb < AmdGpu::NUM_COLOR_BUFFERS; ++cb) {
            const auto& col = regs.color_buffers[cb];
            if (col && regs.color_target_mask.GetMask(cb) != 0 &&
                texture_cache.IsMetaCleared(col.CmaskAddress(), col.BaseSlice())) {
                return false;
            }
        }
    }
    ++hit->hits_total;
    ++hit->hits_window;
    return true;
}

void Rasterizer::InspectDumpPass(const PassInspect::PassRec& pass) {
    auto& st = *inspect;
    for (const auto& t : pass.targets) {
        if (st.dump_images >= 400) {
            ++st.dump_skipped;
            continue;
        }
        const VideoCore::ImageId id{t.image_index};
        if (!texture_cache.IsImageAllocated(id)) {
            ++st.dump_skipped;
            continue;
        }
        auto& image = texture_cache.GetImage(id);
        const auto& info = image.info;
        const bool has_depth = bool(image.aspect_mask & vk::ImageAspectFlagBits::eDepth);
        const bool has_colour = bool(image.aspect_mask & vk::ImageAspectFlagBits::eColor);
        if (info.guest_address != t.addr || info.num_samples > 1 || (!has_depth && !has_colour)) {
            ++st.dump_skipped;
            continue;
        }
        const u32 w = info.size.width, h = info.size.height;
        u32 texel = 4;
        if (has_depth) {
            texel = info.pixel_format == vk::Format::eD16Unorm ||
                            info.pixel_format == vk::Format::eD16UnormS8Uint
                        ? 2u
                        : 4u;
        } else {
            const auto block = vk::blockExtent(info.pixel_format);
            if (block[0] != 1 || block[1] != 1) {
                ++st.dump_skipped;
                continue;
            }
            texel = vk::blockSize(info.pixel_format);
        }
        const u64 bytes = u64(w) * h * texel;
        if (!w || !h || !texel || bytes > (96ull << 20)) {
            ++st.dump_skipped;
            continue;
        }
        auto& staging_pool = runtime.GetStagingPool();
        const auto staging = staging_pool.Request(bytes, VideoCore::MemoryType::HostCached,
                                                  instance.StorageMinAlignment());
        const vk::BufferImageCopy copy = {
            .bufferOffset = staging.offset,
            .bufferRowLength = 0,
            .bufferImageHeight = 0,
            .imageSubresource =
                {
                    .aspectMask = has_depth ? vk::ImageAspectFlagBits::eDepth
                                            : vk::ImageAspectFlagBits::eColor,
                    .mipLevel = 0,
                    .baseArrayLayer = 0,
                    .layerCount = 1,
                },
            .imageOffset = {0, 0, 0},
            .imageExtent = {w, h, 1},
        };
        const std::array copies{copy};
        runtime.DownloadImage(&image, staging.buffer, copies);
        scheduler.Finish();
        staging.buffer->Invalidate(staging.offset, bytes);
        PassInspect::DumpJob job;
        const std::string slot = t.slot == 8   ? std::string{"depth"}
                                 : t.slot == 9 ? std::string{"storage"}
                                               : fmt::format("c{}", t.slot);
        job.path = st.dump_dir / fmt::format("p{:03}_{}_{}_{}x{}_{}_{:x}", pass.index, pass.kind,
                                             PassInspect::Slug(pass.label), w, h, slot, t.addr);
        job.data.assign(staging.mapped, staging.mapped + bytes);
        job.fmt = info.pixel_format;
        job.is_depth = has_depth;
        job.w = w;
        job.h = h;
        job.texel = texel;
        PassInspect::DumpWriter::Get().Push(std::move(job));
        ++st.dump_images;
    }
}

void Rasterizer::InspectWriteFrame(std::vector<PassInspect::PassRec>& passes, u64 frame,
                                   const std::vector<PassInspect::PassRec>& next) {
    auto& st = *inspect;
    std::string out;
    for (const auto& p : passes) {
        std::string targets;
        for (const auto& t : p.targets) {
            const std::string slot = t.slot == 8   ? std::string{"d"}
                                     : t.slot == 9 ? std::string{"s"}
                                                   : fmt::format("c{}", t.slot);
            fmt::format_to(std::back_inserter(targets), "{}{}:{:#x}:{}:{}x{}",
                           targets.empty() ? "" : ";", slot, t.addr, vk::to_string(t.fmt), t.w,
                           t.h);
        }
        const std::string rule = PassInspect::SuggestRule(p.kind, p.w, p.h);
        fmt::format_to(std::back_inserter(out),
                       "{},{},{},\"{}\",{},{},{},{},{},{},{},{},{:#x},{:#x},{},{},{},{},{},{}\n",
                       frame, p.index, p.kind, p.label, p.w, p.h, p.reg_w, p.reg_h, p.ncolor,
                       p.depth ? 1 : 0, p.draws, p.skipped, p.vs, p.ps, targets,
                       PassInspect::PassList(p.reads, "@prev"), p.static_reads,
                       PassInspect::PassList(p.read_by, "@next"), p.read_by.empty() ? 1 : 0,
                       rule);
        // catalogue: what kinds of passes the game runs, over all sampled frames
        const std::string fmt0 =
            p.targets.empty() ? std::string{"-"} : vk::to_string(p.targets[0].fmt);
        const std::string key =
            fmt::format("{}|{}|c{}|{}|{}", p.label, p.kind, p.ncolor, p.depth ? "D" : "-", fmt0);
        auto& c = st.cat[key];
        if (c.passes == 0) {
            c.label = p.label;
            c.kind = p.kind;
            c.ncolor = p.ncolor;
            c.depth = p.depth;
            c.fmt = fmt0;
            c.rule = rule;
        }
        if (c.last_frame != frame) {
            c.last_frame = frame;
            ++c.frames;
        }
        ++c.passes;
        c.draws += p.draws;
        c.draws_max = std::max(c.draws_max, p.draws);
        c.unread += p.read_by.empty() ? 1 : 0;
        PassInspect::AddUnique(c.sizes, fmt::format("{}x{}", p.w, p.h), 8);
        for (const u32 r : p.read_by) {
            const u32 idx = r & ~PassInspect::kOtherFrame;
            const auto& src = (r & PassInspect::kOtherFrame) ? next : passes;
            if (idx < src.size()) {
                PassInspect::AddUnique(c.readers,
                                       src[idx].label + ((r & PassInspect::kOtherFrame)
                                                             ? std::string{" (next frame)"}
                                                             : std::string{}),
                                       8);
            }
        }
    }
    if (st.graph) {
        std::fwrite(out.data(), 1, out.size(), st.graph);
        std::fflush(st.graph);
    }
    ++st.samples;
    // Rewrite the catalogue (small) after every sampled frame.
    std::vector<const PassInspect::CatEntry*> list;
    for (const auto& [k, c] : st.cat) {
        list.push_back(&c);
    }
    std::sort(list.begin(), list.end(),
              [](const auto* a, const auto* b) { return a->draws > b->draws; });
    std::string cat = fmt::format("# {} sampled frames (last gpu frame {}); draws_per_frame = "
                                  "draws / frames the kind was seen in\n",
                                  st.samples, frame);
    cat += "label,kind,colour,depth,format,frames_seen,passes,draws_per_frame,draws_max,"
           "unread_passes,sizes,read_by,rule\n";
    for (const auto* c : list) {
        std::string sizes, readers;
        for (const auto& s : c->sizes) {
            sizes += (sizes.empty() ? "" : " ") + s;
        }
        for (const auto& s : c->readers) {
            readers += (readers.empty() ? "" : "; ") + s;
        }
        fmt::format_to(std::back_inserter(cat), "\"{}\",{},{},{},{},{},{},{:.1f},{},{},{},\"{}\",{}\n",
                       c->label, c->kind, c->ncolor, c->depth ? 1 : 0, c->fmt, c->frames,
                       c->passes, c->frames ? double(c->draws) / double(c->frames) : 0.0,
                       c->draws_max, c->unread, sizes, readers, c->rule);
    }
    if (std::FILE* f = std::fopen((st.log_dir / "nhl24_passcat.csv").string().c_str(), "wb")) {
        std::fwrite(cat.data(), 1, cat.size(), f);
        std::fclose(f);
    }
}

} // namespace Vulkan
