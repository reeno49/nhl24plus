// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <chrono>
#include <string>
#include <vector>
#include <cstdlib>
#include <cstdio>
#include <ctime>
#include <cstring>
#include <array>
#include <bit>
#include <span>
#include "common/diag_log.h"
#include "common/io_file.h"
#include "common/path_util.h"
#include <tuple>
#include <utility>
#include <limits>
#include <xxhash.h>

#include "common/assert.h"
#include "common/thread.h"
#include "video_core/perf_counters.h"
#include "video_core/draw_census.h" // nhlport stage 12a
#include "video_core/upload_prof.h" // nhlport stage 16a
#include "common/debug.h"
#include "common/div_ceil.h"
#include "common/hash.h"
#include "core/emulator_settings.h"
#include "core/memory.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/page_manager.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/host_compatibility.h"
#include "video_core/texture_cache/texture_cache.h"
#include <vulkan/vulkan_format_traits.hpp>
#include "video_core/texture_cache/tile_manager.h"

#include <vk_mem_alloc.h>

namespace VideoCore {

static constexpr u32 MAX_IMAGES = std::numeric_limits<u16>::max();
static constexpr u32 MAX_IMAGE_VIEWS = std::numeric_limits<u16>::max();
static constexpr u32 MAX_SAMPLERS = std::numeric_limits<u16>::max();

// nhlport: extra diagnostics (texture-cache breakdown, VMA dump, image timing) only run with
// NHLPORT_DIAG=1.
static bool NhlDiag() {
    static const bool enabled = [] {
        const char* env = std::getenv("NHLPORT_DIAG");
        return env && env[0] == '1';
    }();
    return enabled;
}

// nhlport: time spent creating images (vmaCreateImage + views), to see how much of the scene-change
// hitches it explains. Bursts above 8 ms per GC tick are written to nhl24_vkfail.txt.
static std::atomic<u64> g_img_create_ns{0};
static std::atomic<u64> g_img_create_n{0};
static std::atomic<u64> g_img_create_total_ns{0};
template <typename F>
static auto TimedInsert(F&& f) {
    if (!NhlDiag()) {
        return f();
    }
    const auto t0 = std::chrono::steady_clock::now();
    auto id = f();
    const u64 ns = static_cast<u64>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0)
            .count());
    g_img_create_ns += ns;
    g_img_create_total_ns += ns;
    ++g_img_create_n;
    if (UploadProf::on) { // nhlport stage 16a
        UploadProf::create_ns += ns;
    }
    return id;
}

TextureCache::TextureCache(const Vulkan::Instance& instance_, Vulkan::Scheduler& scheduler_,
                           Vulkan::Runtime& runtime_, AmdGpu::Liverpool* liverpool_,
                           BufferCache& buffer_cache_, PageManager& tracker_)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_}, liverpool{liverpool_},
      buffer_cache{buffer_cache_}, tracker{tracker_}, slot_images{MAX_IMAGES},
      slot_image_views{MAX_IMAGE_VIEWS}, slot_samplers{MAX_SAMPLERS},
      blit_helper{instance, scheduler},
      tile_manager{instance, scheduler, runtime, buffer_cache.GetStreamBuffer()},
      readback_linear_images{EmulatorSettings.IsReadbackLinearImagesEnabled()} {

    u32 max_samplers = instance.GetMaxSamplerAllocationCount();
    trigger_gc_samplers = max_samplers * 3 / 4;
    pressure_gc_samplers = max_samplers * 7 / 8;
    critical_gc_samplers = max_samplers * 15 / 16;

    // Set up garbage collection parameters.
    // nhlport: NHL 24 is heavy on VRAM. The budget-based thresholds let the texture cache grow
    // past the card's budget (5.6 GB used of 5.1 GB on a 6 GB laptop GPU), so always use the
    // fixed, lower thresholds below (same as the old binary "patch 1").
    // Set NHLPORT_GC_BUDGET=1 to use the upstream budget-based thresholds instead.
    static const bool use_budget_gc = [] {
        const char* env = std::getenv("NHLPORT_GC_BUDGET");
        return env && env[0] == '1';
    }();
    if (!use_budget_gc || !instance.CanReportMemoryUsage()) {
        trigger_gc_memory = 0;
        pressure_gc_memory = DEFAULT_PRESSURE_GC_MEMORY;
        critical_gc_memory = DEFAULT_CRITICAL_GC_MEMORY;
        return;
    }

    const s64 device_local_memory = static_cast<s64>(instance.GetTotalMemoryBudget());
    const s64 min_spacing_expected = device_local_memory - 1_GB;
    const s64 min_spacing_critical = device_local_memory - 512_MB;
    const s64 mem_threshold = std::min<s64>(device_local_memory, TARGET_GC_THRESHOLD);
    const s64 min_vacancy_expected = (6 * mem_threshold) / 10;
    const s64 min_vacancy_critical = (2 * mem_threshold) / 10;
    const s64 min_pressure_floor =
        std::clamp<s64>(device_local_memory / 4, 256_MB, DEFAULT_PRESSURE_GC_MEMORY);
    const s64 min_critical_floor =
        std::clamp<s64>(device_local_memory / 2, 512_MB, DEFAULT_CRITICAL_GC_MEMORY);
    pressure_gc_memory = static_cast<u64>(
        std::max<s64>(std::min(device_local_memory - min_vacancy_expected, min_spacing_expected),
                      min_pressure_floor));
    critical_gc_memory = static_cast<u64>(
        std::max<s64>(std::min(device_local_memory - min_vacancy_critical, min_spacing_critical),
                      min_critical_floor));
    trigger_gc_memory = static_cast<u64>((device_local_memory - mem_threshold) / 2);
}

TextureCache::~TextureCache() = default;

void TextureCache::ProcessDownloadImages() {
    std::unique_lock lk{download_images_mutex};
    for (const ImageId image_id : download_images) {
        DownloadImageMemory(image_id, true);
    }
    download_images.clear();
}

void TextureCache::DownloadImageMemory(ImageId image_id, bool sync) {
    Image& image = slot_images[image_id];
    if (False(image.flags & ImageFlagBits::GpuModified)) {
        return;
    }
    const u32 download_size = image.info.pitch * image.info.size.height * image.info.size.depth *
                              image.info.resources.layers * (image.info.num_bits / 8);
    ASSERT(download_size <= image.info.guest_size);
    const auto download =
        runtime.GetStagingPool().Request(download_size, MemoryType::HostCached, 16, !sync);
    const vk::BufferImageCopy image_download = {
        .bufferOffset = download.offset,
        .bufferRowLength = image.info.pitch,
        .bufferImageHeight = image.info.size.height,
        .imageSubresource =
            {
                .aspectMask = image.info.props.is_depth ? vk::ImageAspectFlagBits::eDepth
                                                        : vk::ImageAspectFlagBits::eColor,
                .mipLevel = 0,
                .baseArrayLayer = 0,
                .layerCount = image.info.resources.layers,
            },
        .imageOffset = {0, 0, 0},
        .imageExtent = {image.info.size.width, image.info.size.height, image.info.size.depth},
    };
    runtime.DownloadImage(&image, download.buffer, std::span{&image_download, 1});
    if (sync) {
        scheduler.Finish();
        download.Invalidate();
        Core::Memory::Instance()->TryWriteBacking(std::bit_cast<u8*>(image.info.guest_address),
                                                  download.mapped, download_size);
    } else {
        scheduler.DeferPriorityOperation(
            [this, device_addr = image.info.guest_address, download, download_size] {
                download.Invalidate();
                Core::Memory::Instance()->TryWriteBacking(std::bit_cast<u8*>(device_addr),
                                                          download.mapped, download_size);
                runtime.GetStagingPool().FreeDeferred(download);
            });
    }
}

void TextureCache::MarkAsMaybeDirty(ImageId image_id, Image& image) {
    if (image.hash == 0) {
        // Initialize hash
        const u8* addr = std::bit_cast<u8*>(image.info.guest_address);
        image.hash = XXH3_64bits(addr, image.info.guest_size);
    }
    image.flags |= ImageFlagBits::MaybeCpuDirty;
    UntrackImage(image_id);
}

static bool StreamedTexturesEnabled() {
    static const bool enabled = [] {
        const char* env = std::getenv("NHLPORT_STREAMED");
        return !(env && env[0] == '0');
    }();
    return enabled;
}

static bool SkipSmallGpuInvalidations() {
    static const bool enabled = [] {
        const char* env = std::getenv("NHLPORT_GPU_INVAL_SMALL");
        return !(env && env[0] == '1');
    }();
    return enabled;
}

void TextureCache::InvalidateMemory(VAddr addr, size_t size, bool from_cp) {
    const auto pages_start = PageManager::GetPageAddr(addr);
    const auto pages_end = PageManager::GetNextPageAddr(addr + size - 1);

    SmallVector<ImageId, 8> image_ids;
    {
        std::shared_lock lk{page_table_mutex};
        ForEachImageInRegion(pages_start, pages_end - pages_start,
                             [&](ImageId image_id, Image&) { image_ids.push_back(image_id); });
    }

    for (const auto image_id : image_ids) {
        Image& image = slot_images[image_id];
        std::scoped_lock lk{image.mutex};

        const auto image_begin = image.info.guest_address;
        const auto image_end = image.info.guest_address + image.info.guest_size;
        if (image.Overlaps(addr, size)) {
            // Modified region overlaps image, so the image was definitely accessed by this fault.
            // Untrack the image, so that the range is unprotected and the guest can write freely.
            if (VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
                VideoCore::Perf::DrawLog(fmt::format(
                    "cpu-inval f{} d{} addr {:#x} size {} -> id {} {}x{} {} @ {:#x} rt {} gpumod {} thread {}",
                    VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed),
                    VideoCore::Perf::draw_index.load(std::memory_order_relaxed), addr, size, image_id.index,
                    image.info.size.width, image.info.size.height, vk::to_string(image.info.pixel_format),
                    image.info.guest_address, u32(image.usage.render_target),
                    u32(True(image.flags & ImageFlagBits::GpuModified)), Common::GetCurrentThreadName()));
            }
            (from_cp ? Diag::C::tc_cp_inval : Diag::C::tc_cpu_inval)
                .fetch_add(1, std::memory_order_relaxed);
            if (from_cp) {
                // Render targets and GPU-written images keep their GPU copy; the inline write
                // is patched into the buffer cache. Sampled textures (glyph pages) re-upload.
                if (image.usage.render_target || image.usage.depth_target ||
                    True(image.flags & ImageFlagBits::GpuModified)) {
                    continue;
                }
                image.cp_written = true;
                image.streamed = false;
                image.flags |= ImageFlagBits::CpuDirty;
                continue;
            }
            image.flags |= ImageFlagBits::CpuDirty;
            UntrackImage(image_id);
            ++image.cpu_fault_count;
            {
                const u64 frame = VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed);
                if (image.last_fault_frame != frame) {
                    image.last_fault_frame = frame;
                    ++image.fault_frames;
                }
            }
            if (image.fault_frames >= 8 && !image.streamed && !image.cp_written && StreamedTexturesEnabled() &&
                !image.info.props.is_block && image.info.guest_size <= (8u << 20) &&
                image.info.guest_size >= (256u << 10)) {
                image.streamed = true;
                VideoCore::Perf::streamed_images.fetch_add(1, std::memory_order_relaxed);
                LOG_INFO(Render, "streamed texture: id {} {}x{} {} @ {:#x} (uploaded once per frame)",
                         image_id.index, image.info.size.width, image.info.size.height,
                         vk::to_string(image.info.pixel_format), image.info.guest_address);
            }
        } else if (pages_end < image_end) {
            // This page access may or may not modify the image.
            // We should not mark it as dirty now. If it really was modified
            // it will receive more invalidations on its other pages.
            // Remove tracking from this page only.
            UntrackImageHead(image_id);
        } else if (image_begin < pages_start) {
            // This page access does not modify the image but the page should be untracked.
            // We should not mark this image as dirty now. If it really was modified
            // it will receive more invalidations on its other pages.
            UntrackImageTail(image_id);
        } else {
            // Image begins and ends on this page so it can not receive any more invalidations.
            // We will check it's hash later to see if it really was modified.
            MarkAsMaybeDirty(image_id, image);
        }
    }
}

/// nhlport: NHLPORT_FIRST_SHELF=verify found a difference between the short and the full search.
static void NoteShelfDifference(const char* where, VAddr address, u64 size) {
    Speed::Count(Speed::shelf_diff);
    const u64 n = Speed::shelf_diff.load(std::memory_order_relaxed);
    if (n <= 50 || n % 5000 == 0) {
        LOG_ERROR(Render, "first shelf differs #{}: {} @ {:#x} size {:#x}", n, where, address, size);
    }
}

void TextureCache::InvalidateMemoryFromGPU(VAddr address, size_t max_size) {
    const auto invalidate = [&](ImageId image_id, Image& image) {
        // Only consider images that match base address.
        // TODO: Maybe also consider subresources
        if (image.info.guest_address != address) {
            return;
        }
        // nhlport: NHL 24's compute metadata clears (16 KB CMASK-sized writes) land on the base
        // address of live 1080p render / depth targets every frame; reloading the whole 8 MB
        // target from the buffer cache for that is wasted work (the target is cleared or fully
        // redrawn before use anyway). Writes smaller than 1/8 of a GPU-rendered target are ignored
        // (NHLPORT_GPU_INVAL_SMALL=1 restores the upstream behaviour).
        if (SkipSmallGpuInvalidations() && (image.usage.render_target || image.usage.depth_target) &&
            True(image.flags & ImageFlagBits::GpuModified) && max_size * 8 < image.info.guest_size) {
            VideoCore::Perf::gpu_inval_skipped.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        // Ensure image is reuploaded when accessed again.
        if (VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
            VideoCore::Perf::DrawLog(fmt::format(
                "gpu-inval f{} d{} src {} addr {:#x} size {:#x} -> id {} {}x{} {} @ {:#x} rt {} gpumod {}",
                VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed),
                VideoCore::Perf::draw_index.load(std::memory_order_relaxed), VideoCore::Perf::inval_source,
                address, max_size, image_id.index, image.info.size.width, image.info.size.height,
                vk::to_string(image.info.pixel_format), image.info.guest_address,
                u32(image.usage.render_target), u32(True(image.flags & ImageFlagBits::GpuModified))));
        }
        Diag::C::tc_gpu_inval.fetch_add(1, std::memory_order_relaxed);
        image.flags |= ImageFlagBits::GpuDirty;
    };
    if (Speed::FirstShelf()) { // nhlport: only images that start at the address count
        ForEachImageStartingAt(address, max_size, invalidate);
        return;
    }
    if (Speed::first_shelf_verify) [[unlikely]] {
        SmallVector<ImageId, 8> full, shelf;
        ForEachImageInRegion(address, max_size, [&](ImageId id, Image& image) {
            if (image.info.guest_address == address) {
                full.push_back(id);
            }
        });
        ForEachImageStartingAt(address, max_size, [&](ImageId id, Image&) { shelf.push_back(id); });
        if (!std::equal(full.begin(), full.end(), shelf.begin(), shelf.end())) {
            NoteShelfDifference("gpu write", address, max_size);
        }
    }
    ForEachImageInRegion(address, max_size, invalidate);
}

bool TextureCache::HasImageInRegion(VAddr cpu_addr, size_t size) {
    if (size == 0) {
        return false;
    }
    std::shared_lock lk{page_table_mutex};
    const u64 page_end = (cpu_addr + size - 1) >> Traits::PAGE_BITS;
    for (u64 page = cpu_addr >> Traits::PAGE_BITS; page <= page_end; ++page) {
        const auto it = page_table.find(page);
        if (it == nullptr) {
            continue;
        }
        for (const auto& entry : it->entries) {
            if (entry.Overlaps(cpu_addr, size)) {
                return true;
            }
        }
    }
    return false;
}

void TextureCache::UnmapMemory(VAddr cpu_addr, size_t size) {
    SmallVector<ImageId, 16> deleted_images;
    ForEachImageInRegion(cpu_addr, size, [&](ImageId id, Image&) { deleted_images.push_back(id); });
    for (const ImageId id : deleted_images) {
        // TODO: Download image data back to host.
        VideoCore::Perf::NoteFree(VideoCore::Perf::FreeUnmap);
        FreeImage(id);
    }
}

ImageId TextureCache::ResolveDepthOverlap(const ImageInfo& requested_info, BindingType binding,
                                          ImageId cache_image_id) {
    auto& cache_image = slot_images[cache_image_id];

    if (!cache_image.info.props.is_depth && !requested_info.props.is_depth) {
        return {};
    }

    const bool stencil_match =
        requested_info.props.has_stencil == cache_image.info.props.has_stencil;
    const bool bpp_match = requested_info.num_bits == cache_image.info.num_bits;

    // If an image in the cache has less slices we need to expand it
    bool recreate = cache_image.info.resources < requested_info.resources;

    switch (binding) {
    case BindingType::Texture:
        // The guest requires a depth sampled texture, but cache can offer only Rxf. Need to
        // recreate the image.
        recreate |= requested_info.props.is_depth && !cache_image.info.props.is_depth;
        break;
    case BindingType::Storage:
        // If the guest is going to use previously created depth as storage, the image needs to be
        // recreated. (TODO: Probably a case with linear rgba8 aliasing is legit)
        recreate |= cache_image.info.props.is_depth;
        break;
    case BindingType::RenderTarget:
        // Render target can have only Rxf format. If the cache contains only Dx[S8] we need to
        // re-create the image.
        ASSERT(!requested_info.props.is_depth);
        recreate |= cache_image.info.props.is_depth;
        break;
    case BindingType::DepthTarget:
        // The guest has requested previously allocated texture to be bound as a depth target.
        // In this case we need to convert Rx float to a Dx[S8] as requested
        recreate |= !cache_image.info.props.is_depth;

        // The guest is trying to bind a depth target and cache has it. Need to be sure that aspects
        // and bpp match
        recreate |= cache_image.info.props.is_depth && !(stencil_match && bpp_match);
        break;
    default:
        break;
    }

    if (recreate) {
        VideoCore::Perf::tc_depth_recreate.fetch_add(1, std::memory_order_relaxed);
        {
            static std::atomic<u64> n{0};
            const u64 k = n.fetch_add(1, std::memory_order_relaxed);
            if (k < 60 || k % 2000 == 0) {
                LOG_INFO(Render, "depth-recreate #{} binding {}: cache {}x{} {} mips {} layers {} depth {} -> req {}x{} {} mips {} layers {} depth {} @ {:#x}",
                         k, static_cast<u32>(binding), cache_image.info.size.width, cache_image.info.size.height,
                         vk::to_string(cache_image.info.pixel_format), cache_image.info.resources.levels,
                         cache_image.info.resources.layers, u32(cache_image.info.props.is_depth),
                         requested_info.size.width, requested_info.size.height,
                         vk::to_string(requested_info.pixel_format), requested_info.resources.levels,
                         requested_info.resources.layers, u32(requested_info.props.is_depth),
                         requested_info.guest_address);
            }
        }
        auto new_info = requested_info;
        new_info.resources = std::max(requested_info.resources, cache_image.info.resources);
        new_info.UpdateSize();
        const auto new_image_id = TimedInsert([&] { return slot_images.Insert(instance, runtime, slot_image_views, new_info); });
        RegisterImage(new_image_id);

        // Inherit image usage
        auto& new_image = slot_images[new_image_id];
        new_image.usage = cache_image.usage;
        if (new_info.num_samples == 1 &&
            (new_info.resources.layers > cache_image.info.resources.layers ||
             new_info.resources.levels > cache_image.info.resources.levels)) {
            const UploadProf::Scope prof{UploadProf::Role::DepthRecreate, false, false, true};
            RefreshImage(new_image);
        }
        new_image.flags &= ~ImageFlagBits::Dirty;
        // When creating a depth buffer through overlap resolution don't clear it on first use.
        new_image.info.meta_info.htile_clear_mask = 0;
        // nhlport: NHL 24 aliases its depth buffer memory with a colour render target of the same
        // size and switches between the two every frame. Reinterpreting the old bits is only
        // meaningful when the new image is going to be *read* (texture / storage); for a render or
        // depth target the game overwrites the surface and the copied bits (depth shown as colour)
        // only cost a full-size copy per frame and leak garbage into untouched regions.
        const bool contents_matter =
            binding == BindingType::Texture || binding == BindingType::Storage;
        if (contents_matter) {
            runtime.CopyColorAndDepth(&cache_image, &new_image);
        } else {
            VideoCore::Perf::tc_depth_skip.fetch_add(1, std::memory_order_relaxed);
        }

        // Free the cache image.
        VideoCore::Perf::NoteFree(VideoCore::Perf::FreeDepthRecreate);
        FreeImage(cache_image_id);
        return new_image_id;
    }

    // Will be handled by view
    return cache_image_id;
}

std::tuple<ImageId, int, int> TextureCache::ResolveOverlap(const ImageInfo& image_info,
                                                           BindingType binding,
                                                           ImageId cache_image_id,
                                                           ImageId merged_image_id) {
    VideoCore::Perf::tc_overlap.fetch_add(1, std::memory_order_relaxed);
    VideoCore::Perf::current_request = &image_info;
    VideoCore::Perf::current_binding = static_cast<u32>(binding);

    auto& cache_image = slot_images[cache_image_id];
    const bool safe_to_delete =
        scheduler.CurrentTick() - cache_image.tick_accessed_last > NUM_FRAMES_BEFORE_REMOVAL;

    // Equal address
    if (image_info.guest_address == cache_image.info.guest_address) {
        const u32 lhs_block_size = image_info.num_bits * image_info.num_samples;
        const u32 rhs_block_size = cache_image.info.num_bits * cache_image.info.num_samples;
        if (image_info.BlockDim() != cache_image.info.BlockDim() ||
            lhs_block_size != rhs_block_size) {
            // Very likely this kind of overlap is caused by allocation from a pool.
            if (safe_to_delete) {
                VideoCore::Perf::NoteFree(VideoCore::Perf::FreePoolAlias);
                FreeImage(cache_image_id);
            } else {
                NoteStaleAlias(cache_image_id);
            }
            return {merged_image_id, -1, -1};
        }

        if (const auto depth_image_id = ResolveDepthOverlap(image_info, binding, cache_image_id)) {
            return {depth_image_id, -1, -1};
        }

        // nhlport: dynamic resolution re-describes the same surface with a new width, height and
        // pitch every few frames. A view of a smaller or larger host image clips draws and shifts
        // normalized sampling, so the image is recreated at the requested size with the common
        // region carried over.
        if (image_info.size != cache_image.info.size &&
            image_info.type == AmdGpu::ImageType::Color2D &&
            cache_image.info.type == AmdGpu::ImageType::Color2D &&
            image_info.pixel_format == cache_image.info.pixel_format &&
            image_info.num_samples == cache_image.info.num_samples &&
            image_info.resources.layers == 1 && cache_image.info.resources.layers == 1 &&
            !image_info.props.is_block && !cache_image.info.props.is_block) {
            ImageInfo resized_info = image_info;
            resized_info.resources.levels = std::min<u32>(
                std::max(image_info.resources.levels, cache_image.info.resources.levels),
                std::bit_width(std::max(image_info.size.width, image_info.size.height)));
            resized_info.UpdateSize();
            return {ExpandImage(resized_info, cache_image_id), -1, -1};
        }

        // Compressed view of uncompressed image with same block size.
        if (image_info.props.is_block && !cache_image.info.props.is_block) {
            return {ExpandImage(image_info, cache_image_id), -1, -1};
        }

        if (image_info.guest_size == cache_image.info.guest_size &&
            (image_info.type == AmdGpu::ImageType::Color3D ||
             cache_image.info.type == AmdGpu::ImageType::Color3D)) {
            return {ExpandImage(image_info, cache_image_id), -1, -1};
        }

        const bool pow2_padding_only =
            image_info.props.is_pow2 != cache_image.info.props.is_pow2 &&
            image_info.tile_mode == cache_image.info.tile_mode &&
            image_info.size == cache_image.info.size &&
            image_info.pitch == cache_image.info.pitch && image_info.resources.levels == 1 &&
            cache_image.info.resources.levels == 1 && image_info.resources.layers == 1 &&
            cache_image.info.resources.layers == 1;

        // Size and resources are less than or equal, use image view.
        if (image_info.pixel_format != cache_image.info.pixel_format ||
            image_info.guest_size <= cache_image.info.guest_size || pow2_padding_only) {
            auto result_id = merged_image_id ? merged_image_id : cache_image_id;
            const auto& result_image = slot_images[result_id];
            const bool is_compatible =
                IsVulkanFormatCompatible(result_image.info.pixel_format, image_info.pixel_format);
            if (!is_compatible) {
                static std::atomic<u64> n{0};
                const u64 k = n.fetch_add(1, std::memory_order_relaxed);
                if (k < 60 || k % 2000 == 0) {
                    LOG_INFO(Render, "incompatible view #{}: binding {} wants {}x{} {} but cache has {}x{} {} mips {} depth {} @ {:#x}",
                             k, static_cast<u32>(binding), image_info.size.width, image_info.size.height,
                             vk::to_string(image_info.pixel_format), result_image.info.size.width,
                             result_image.info.size.height, vk::to_string(result_image.info.pixel_format),
                             result_image.info.resources.levels, u32(result_image.info.props.is_depth),
                             image_info.guest_address);
                }
                VideoCore::Perf::tc_incompatible.fetch_add(1, std::memory_order_relaxed);
                NoteStaleAlias(cache_image_id);
            }
            return {is_compatible ? result_id : ImageId{}, -1, -1};
        }

        // Size and resources are greater, expand the image.
        if (image_info.type == cache_image.info.type &&
            image_info.resources > cache_image.info.resources) {
            return {ExpandImage(image_info, cache_image_id), -1, -1};
        }

        // Size is greater but resources are not, because the tiling mode is different.
        // Likely the address is reused for a image with a different tiling mode.
        if (image_info.tile_mode != cache_image.info.tile_mode) {
            if (safe_to_delete) {
                VideoCore::Perf::NoteFree(VideoCore::Perf::FreeTileMode);
                FreeImage(cache_image_id);
            } else {
                NoteStaleAlias(cache_image_id);
            }
            return {merged_image_id, -1, -1};
        }

        // Same format and tiling, larger guest size but fewer resources: the address was reused
        // for a different image. Log the first few and recover instead of aborting.
        static std::atomic<u64> unresolved_overlaps{0};
        if (unresolved_overlaps.fetch_add(1, std::memory_order_relaxed) < 3) {
            // Enhanced debug logging for unreachable case
            // Calculate expected size based on format and dimensions
            u64 expected_size =
                (static_cast<u64>(image_info.size.width) * static_cast<u64>(image_info.size.height) *
                 static_cast<u64>(image_info.size.depth) * static_cast<u64>(image_info.num_bits) / 8);
            LOG_ERROR(Render_Vulkan,
                      "Unresolvable image overlap with equal memory address:\n"
                      "=== OLD IMAGE (cached) ===\n"
                      "  Address:        {:#x}\n"
                      "  Size:           {:#x} bytes\n"
                      "  Format:         {}\n"
                      "  Type:           {}\n"
                      "  Width:          {}\n"
                      "  Height:         {}\n"
                      "  Depth:          {}\n"
                      "  Pitch:          {}\n"
                      "  Mip levels:     {}\n"
                      "  Array layers:   {}\n"
                      "  Samples:        {}\n"
                      "  Tile mode:      {:#x}\n"
                      "  Block size:     {} bits\n"
                      "  Is block-comp:  {}\n"
                      "  Guest size:     {:#x}\n"
                      "  Last accessed:  tick {}\n"
                      "  Safe to delete: {}\n"
                      "  isPow2:         {}\n"
                      "  Alt tile:       {}\n"
                      "\n"
                      "=== NEW IMAGE (requested) ===\n"
                      "  Address:        {:#x}\n"
                      "  Size:           {:#x} bytes\n"
                      "  Format:         {}\n"
                      "  Type:           {}\n"
                      "  Width:          {}\n"
                      "  Height:         {}\n"
                      "  Depth:          {}\n"
                      "  Pitch:          {}\n"
                      "  Mip levels:     {}\n"
                      "  Array layers:   {}\n"
                      "  Samples:        {}\n"
                      "  Tile mode:      {:#x}\n"
                      "  Block size:     {} bits\n"
                      "  Is block-comp:  {}\n"
                      "  Guest size:     {:#x}\n"
                      "  isPow2:         {}\n"
                      "  Alt tile:       {}\n"
                      "\n"
                      "=== COMPARISON ===\n"
                      "  Same format:           {}\n"
                      "  Same type:             {}\n"
                      "  Same tile mode:        {}\n"
                      "  Same block size:       {}\n"
                      "  Same BlockDim:         {}\n"
                      "  Same pitch:            {}\n"
                      "  Same pow2:             {}\n"
                      "  Same alt tile:         {}\n"
                      "  Old resources <= new:  {} (old: {}, new: {})\n"
                      "  Old size <= new size:  {}\n"
                      "  Expected size (calc):  {} bytes\n"
                      "  Size ratio (new/expected): {:.2f}x\n"
                      "  Size ratio (new/old):  {:.2f}x\n"
                      "  Old vs expected diff:  {} bytes ({:+.2f}%)\n"
                      "  New vs expected diff:  {} bytes ({:+.2f}%)\n"
                      "  Merged image ID:       {}\n"
                      "  Binding type:          {}\n"
                      "  Current tick:          {}\n"
                      "  Age (ticks since last access): {}",

                      // Old image details
                      cache_image.info.guest_address, cache_image.info.guest_size,
                      vk::to_string(cache_image.info.pixel_format),
                      static_cast<int>(cache_image.info.type), cache_image.info.size.width,
                      cache_image.info.size.height, cache_image.info.size.depth, cache_image.info.pitch,
                      cache_image.info.resources.levels, cache_image.info.resources.layers,
                      cache_image.info.num_samples, static_cast<u32>(cache_image.info.tile_mode),
                      cache_image.info.num_bits, +cache_image.info.props.is_block,
                      cache_image.info.guest_size, cache_image.tick_accessed_last, safe_to_delete,
                      bool(cache_image.info.props.is_pow2), cache_image.info.alt_tile,

                      // New image details
                      image_info.guest_address, image_info.guest_size,
                      vk::to_string(image_info.pixel_format), static_cast<int>(image_info.type),
                      image_info.size.width, image_info.size.height, image_info.size.depth,
                      image_info.pitch, image_info.resources.levels, image_info.resources.layers,
                      image_info.num_samples, static_cast<u32>(image_info.tile_mode),
                      image_info.num_bits, image_info.props.is_block, image_info.guest_size,
                      bool(image_info.props.is_pow2), image_info.alt_tile,

                      // Comparison
                      (image_info.pixel_format == cache_image.info.pixel_format),
                      (image_info.type == cache_image.info.type),
                      (image_info.tile_mode == cache_image.info.tile_mode),
                      (image_info.num_bits == cache_image.info.num_bits),
                      (image_info.BlockDim() == cache_image.info.BlockDim()),
                      (image_info.pitch == cache_image.info.pitch),
                      (image_info.props.is_pow2 == cache_image.info.props.is_pow2),
                      (image_info.alt_tile == cache_image.info.alt_tile),
                      (cache_image.info.resources <= image_info.resources),
                      cache_image.info.resources.levels, image_info.resources.levels,
                      (cache_image.info.guest_size <= image_info.guest_size), expected_size,

                      // Size ratios
                      static_cast<double>(image_info.guest_size) / expected_size,
                      static_cast<double>(image_info.guest_size) / cache_image.info.guest_size,

                      // Difference between actual and expected sizes with percentages
                      static_cast<s64>(cache_image.info.guest_size) - static_cast<s64>(expected_size),
                      (static_cast<double>(cache_image.info.guest_size) / expected_size - 1.0) * 100.0,

                      static_cast<s64>(image_info.guest_size) - static_cast<s64>(expected_size),
                      (static_cast<double>(image_info.guest_size) / expected_size - 1.0) * 100.0,

                      merged_image_id.index, static_cast<int>(binding), scheduler.CurrentTick(),
                      scheduler.CurrentTick() - cache_image.tick_accessed_last);
        }

        if (safe_to_delete) {
            VideoCore::Perf::NoteFree(VideoCore::Perf::FreePoolAlias);
            FreeImage(cache_image_id);
        } else {
            NoteStaleAlias(cache_image_id);
        }
        return {merged_image_id, -1, -1};
    }

    // Right overlap, the image requested is a possible subresource of the image from cache.
    if (image_info.guest_address > cache_image.info.guest_address) {
        if (auto mip = image_info.MipOf(cache_image.info); mip >= 0) {
            if (auto slice = image_info.SliceOf(cache_image.info, mip); slice >= 0) {
                {
                    static std::atomic<u64> n{0};
                    const u64 k = n.fetch_add(1, std::memory_order_relaxed);
                    if (k < 60 || k % 5000 == 0) {
                        LOG_INFO(Render, "right-overlap view #{}: binding {} {}x{} {} @ {:#x} = mip {} slice {} of {}x{} {} mips {} layers {} @ {:#x} (idle {} ticks)",
                                 k, static_cast<u32>(binding), image_info.size.width, image_info.size.height,
                                 vk::to_string(image_info.pixel_format), image_info.guest_address, mip, slice,
                                 cache_image.info.size.width, cache_image.info.size.height,
                                 vk::to_string(cache_image.info.pixel_format), cache_image.info.resources.levels,
                                 cache_image.info.resources.layers, cache_image.info.guest_address,
                                 scheduler.CurrentTick() - cache_image.tick_accessed_last);
                    }
                }
                VideoCore::Perf::tc_right_view.fetch_add(1, std::memory_order_relaxed);
                return {cache_image_id, mip, slice};
            }
        }

        // Image isn't a subresource but a chance overlap.
        if (safe_to_delete) {
            VideoCore::Perf::NoteFree(VideoCore::Perf::FreeRightChance);
            FreeImage(cache_image_id);
        }

        return {{}, -1, -1};
    } else {
        // Left overlap, the image from cache is a possible subresource of the image requested
        if (auto mip = cache_image.info.MipOf(image_info); mip >= 0) {
            if (auto slice = cache_image.info.SliceOf(image_info, mip); slice >= 0) {
                // We have a larger image created and a separate one, representing a subres of it
                // bound as render target. In this case we need to rebind render target.
                if (cache_image.binding.is_target) {
                    cache_image.binding.needs_rebind = 1u;
                    if (merged_image_id) {
                        auto& merged_image = GetImage(merged_image_id);
                        merged_image.binding.is_target = 1u;
                        // nhlport: the subresource may already hold rendered data (an earlier
                        // draw into this mip); on real hardware it is the same memory, so carry
                        // it over instead of leaving the merged mip with stale guest bytes.
                        if (True(cache_image.flags & ImageFlagBits::GpuModified)) {
                            VideoCore::Perf::tc_target_copy.fetch_add(1, std::memory_order_relaxed);
                            runtime.CopyMip(&cache_image, &merged_image, mip, slice);
                        }
                    }

                    VideoCore::Perf::NoteFree(VideoCore::Perf::FreeLeftTarget);
                    FreeImage(cache_image_id);
                    return {merged_image_id, -1, -1};
                }

                // We need to have a larger, already allocated image to copy this one into
                if (merged_image_id) {
                    auto& merged_image = slot_images[merged_image_id];
                    {
                        static std::atomic<u64> n{0};
                        const u64 k = n.fetch_add(1, std::memory_order_relaxed);
                        if (k < 60 || k % 2000 == 0) {
                            LOG_INFO(Render, "left-overlap copy #{}: binding {} {}x{} {} @ {:#x} (idle {} ticks) -> mip {} slice {} of {}x{} {} @ {:#x}",
                                     k, static_cast<u32>(binding), cache_image.info.size.width,
                                     cache_image.info.size.height, vk::to_string(cache_image.info.pixel_format),
                                     cache_image.info.guest_address,
                                     scheduler.CurrentTick() - cache_image.tick_accessed_last, mip, slice,
                                     merged_image.info.size.width, merged_image.info.size.height,
                                     vk::to_string(merged_image.info.pixel_format), merged_image.info.guest_address);
                        }
                    }
                    VideoCore::Perf::tc_left_copy.fetch_add(1, std::memory_order_relaxed);
                    runtime.CopyMip(&cache_image, &merged_image, mip, slice);
                    VideoCore::Perf::NoteFree(VideoCore::Perf::FreeLeftCopy);
                    FreeImage(cache_image_id);
                }
            }
        }
    }

    return {merged_image_id, -1, -1};
}

static bool MipMemoEnabled() {
    static const bool enabled = [] {
        const char* env = std::getenv("NHLPORT_MIP_MEMO");
        return !(env && env[0] == '0');
    }();
    return enabled;
}

void TextureCache::RememberMips(const ImageInfo& info) {
    if (!MipMemoEnabled() || info.resources.levels <= 1 || info.resources.layers != 1 ||
        info.type != AmdGpu::ImageType::Color2D) {
        return;
    }
    auto& levels = mip_memo[MipMemoKey{info.guest_address, info.size.width, info.size.height,
                                       info.pixel_format}];
    levels = std::max(levels, static_cast<u32>(info.resources.levels));
}

void TextureCache::ApplyRememberedMips(ImageInfo& info) const {
    if (!MipMemoEnabled() || info.resources.layers != 1 || info.type != AmdGpu::ImageType::Color2D) {
        return;
    }
    const auto it = mip_memo.find(
        MipMemoKey{info.guest_address, info.size.width, info.size.height, info.pixel_format});
    if (it == mip_memo.end() || it->second <= info.resources.levels) {
        return;
    }
    info.resources.levels = it->second;
    info.UpdateSize();
}

ImageId TextureCache::ExpandImage(const ImageInfo& info, ImageId image_id) {
    VideoCore::Perf::tc_expand.fetch_add(1, std::memory_order_relaxed);
    {
        static std::atomic<u64> n{0};
        const u64 k = n.fetch_add(1, std::memory_order_relaxed);
        const auto& old = slot_images[image_id].info;
        if (k < 60 || k % 5000 == 0) {
            LOG_INFO(Render, "expand #{}: {}x{} {} mips {} layers {} -> {}x{} {} mips {} layers {} @ {:#x}", k,
                     old.size.width, old.size.height, vk::to_string(old.pixel_format), old.resources.levels,
                     old.resources.layers, info.size.width, info.size.height, vk::to_string(info.pixel_format),
                     info.resources.levels, info.resources.layers, info.guest_address);
        }
    }
    RememberMips(info);
    ImageInfo expanded_info = info;
    if (slot_images[image_id].info.resources.levels < info.resources.levels &&
        slot_images[image_id].info.resources.layers == info.resources.layers) {
        ApplyRememberedMips(expanded_info);
    }
    const auto new_image_id = TimedInsert([&] { return slot_images.Insert(instance, runtime, slot_image_views, expanded_info); });
    RegisterImage(new_image_id);

    auto& src_image = slot_images[image_id];
    auto& new_image = slot_images[new_image_id];

    {
        const UploadProf::Scope prof{UploadProf::Role::Expand, false, false, true};
        RefreshImage(new_image);
    }
    runtime.CopyImage(&src_image, &new_image);

    if (src_image.binding.is_bound || src_image.binding.is_target) {
        src_image.binding.needs_rebind = 1u;
    }

    VideoCore::Perf::NoteFree(VideoCore::Perf::FreeExpand);
    FreeImage(image_id);
    TrackImage(new_image_id);
    return new_image_id;
}

ImageId TextureCache::FindImage(ImageDesc& desc, bool exact_fmt) {
    const auto& info = desc.Info();
    ASSERT(info.guest_address != 0);

    ImageId image_id{};

    // Check for a perfect match first
    const auto is_match = [&](const Image& cache_image) {
        if (cache_image.info.guest_address != info.guest_address) {
            return false;
        }
        if (cache_image.info.guest_size != info.guest_size) {
            return false;
        }
        if (cache_image.info.size != info.size) {
            return false;
        }
        if (!IsVulkanFormatCompatible(cache_image.info.pixel_format, info.pixel_format) ||
            (cache_image.info.type != info.type && info.size != Extent3D{1, 1, 1})) {
            return false;
        }
        return !exact_fmt || info.pixel_format == cache_image.info.pixel_format;
    };
    const auto pick = [&](ImageId cache_id, const Image& cache_image) {
        if (image_id) {
            // nhlport: two cached images match the same address and size (aliases that were
            // never freed); the last one wins. Count and sample these ambiguous picks.
            VideoCore::Perf::tc_alias_pick.fetch_add(1, std::memory_order_relaxed);
            static std::atomic<u64> n{0};
            const u64 k = n.fetch_add(1, std::memory_order_relaxed);
            if (k < 60 || k % 2000 == 0) {
                const auto& a = slot_images[image_id].info;
                LOG_INFO(Render,
                         "alias pick #{}: binding {} {}x{} {} @ {:#x}: candidates {} (mips {} idle {}) and {} "
                         "(mips {} idle {}), using the latter",
                         k, static_cast<u32>(desc.type), info.size.width, info.size.height,
                         vk::to_string(info.pixel_format), info.guest_address,
                         vk::to_string(a.pixel_format), a.resources.levels,
                         scheduler.CurrentTick() - slot_images[image_id].tick_accessed_last,
                         vk::to_string(cache_image.info.pixel_format), cache_image.info.resources.levels,
                         scheduler.CurrentTick() - cache_image.tick_accessed_last);
            }
            NoteStaleAlias(image_id);
        }
        image_id = cache_id;
    };

    // nhlport: a perfect match has the same start address, so it is listed in the page of that
    // address. Look there first; the walk over all pages is only needed without a match.
    SmallVector<ImageId, 8> image_ids;
    if (Speed::FirstShelf()) {
        Speed::Count(Speed::finds);
        ForEachImageStartingAt(info.guest_address, info.guest_size,
                               [&](ImageId cache_id, Image& cache_image) {
                                   if (is_match(cache_image)) {
                                       pick(cache_id, cache_image);
                                   }
                               });
        if (!image_id) {
            Speed::Count(Speed::finds_long);
        }
    }
    if (!image_id) {
        ForEachImageInRegion(info.guest_address, info.guest_size,
                             [&](ImageId id, Image& image) { image_ids.push_back(id); });
        for (const auto& cache_id : image_ids) {
            const auto& cache_image = slot_images[cache_id];
            if (is_match(cache_image)) {
                pick(cache_id, cache_image);
            }
        }
    }
    if (Speed::first_shelf_verify) [[unlikely]] {
        Speed::Count(Speed::finds);
        if (!image_id) {
            Speed::Count(Speed::finds_long);
        }
        ImageId shelf_id{};
        ForEachImageStartingAt(info.guest_address, info.guest_size,
                               [&](ImageId cache_id, Image& cache_image) {
                                   if (is_match(cache_image)) {
                                       shelf_id = cache_id;
                                   }
                               });
        if (shelf_id != image_id) {
            NoteShelfDifference("lookup", info.guest_address, info.guest_size);
        }
    }

    // Try to resolve overlaps (if any)
    int view_mip{-1};
    int view_slice{-1};
    if (!image_id) {
        for (const auto& cache_id : image_ids) {
            view_mip = -1;
            view_slice = -1;

            const auto& merged_info = image_id ? slot_images[image_id].info : info;
            auto [overlap_image_id, overlap_view_mip, overlap_view_slice] =
                ResolveOverlap(merged_info, desc.type, cache_id, image_id);
            if (overlap_image_id) {
                image_id = overlap_image_id;
                view_mip = overlap_view_mip;
                view_slice = overlap_view_slice;
            }
        }
    }

    if (image_id) {
        Image& image_resolved = slot_images[image_id];
        if (exact_fmt && info.pixel_format != image_resolved.info.pixel_format) {
            // Cannot reuse this image as we need the exact requested format.
            image_id = {};
        } else if (image_resolved.info.resources < info.resources) {
            // The image was clearly picked up wrong.
            VideoCore::Perf::NoteFree(VideoCore::Perf::FreeResolveFailed);
            FreeImage(image_id);
            image_id = {};
            LOG_WARNING(Render_Vulkan, "Image overlap resolve failed");
        }
    }
    // Create and register a new image
    if (!image_id) {
        RememberMips(info);
        ImageInfo new_info = info;
        if (desc.type == BindingType::Texture || desc.type == BindingType::Storage) {
            ApplyRememberedMips(new_info);
        }
        image_id = TimedInsert([&] { return slot_images.Insert(instance, runtime, slot_image_views, new_info); });
        RegisterImage(image_id);
    }

    VideoCore::Perf::current_request = nullptr;
    Image& image = slot_images[image_id];
    image.tick_accessed_last = scheduler.CurrentTick();
    TouchImage(image);

    // If the image requested is a subresource of the image from cache record its location.
    if (view_mip > 0) {
        desc.view_info.range.base.level = view_mip;
    }
    if (view_slice > 0) {
        desc.view_info.range.base.layer = view_slice;
    }

    return image_id;
}

ImageId TextureCache::FindImageFromRange(VAddr address, size_t size, bool ensure_valid) {
    SmallVector<ImageId, 4> image_ids;
    ForEachImageWithAddress(address, [&](ImageId image_id, Image& image) {
        if (ensure_valid && !image.SafeToDownload()) {
            return;
        }
        image_ids.push_back(image_id);
    });
    if (image_ids.size() == 1) {
        // Sometimes image size might not exactly match with requested buffer size
        // If we only found 1 candidate image use it without too many questions.
        return image_ids.back();
    }
    if (!image_ids.empty()) {
        for (s32 i = 0; i < image_ids.size(); ++i) {
            Image& image = slot_images[image_ids[i]];
            if (image.info.guest_size == size) {
                return image_ids[i];
            }
        }
        LOG_WARNING(Render_Vulkan,
                    "Failed to find exact image match for copy addr={:#x}, size={:#x}", address,
                    size);
    }
    return {};
}

ImageView& TextureCache::FindTexture(ImageId image_id, const ImageDesc& desc) {
    Image& image = slot_images[image_id];
    if (desc.type == BindingType::Storage) {
        image.flags |= ImageFlagBits::GpuModified;
        if (readback_linear_images && (!image.info.props.is_tiled || image.info.size.width <= 8) &&
            image.info.guest_address != 0) {
            std::unique_lock lk{download_images_mutex};
            download_images.emplace(image_id);
        }
    }
    const UploadProf::Scope prof{desc.type == BindingType::Storage ? UploadProf::Role::Storage
                                                                   : UploadProf::Role::Texture};
    UpdateImage(image_id);
    return image.FindView(desc.view_info);
}

ImageView& TextureCache::FindRenderTarget(ImageId image_id, const ImageDesc& desc) {
    Image& image = slot_images[image_id];
    image.flags |= ImageFlagBits::GpuModified;
    if (readback_linear_images && (!image.info.props.is_tiled || image.info.size.width <= 8)) {
        std::unique_lock lk{download_images_mutex};
        download_images.emplace(image_id);
    }
    image.usage.render_target = 1u;
    const UploadProf::Scope prof{UploadProf::Role::Colour};
    UpdateImage(image_id, true);

    // Register meta data for this color buffer
    if (desc.Info().meta_info.cmask_addr) {
        LinkMeta(image, MetaType::CMask, desc.Info().meta_info.cmask_addr, -1,
                 desc.Info().meta_info.cmask_size);
    }

    if (desc.Info().meta_info.fmask_addr) {
        LinkMeta(image, MetaType::FMask, desc.Info().meta_info.fmask_addr);
    }

    return image.FindView(desc.view_info, false);
}

ImageView& TextureCache::FindDepthTarget(ImageId image_id, const ImageDesc& desc) {
    Image& image = slot_images[image_id];
    image.flags |= ImageFlagBits::GpuModified;
    image.usage.depth_target = 1u;
    const UploadProf::Scope prof{UploadProf::Role::Depth};
    UpdateImage(image_id, true);

    // Register meta data for this depth buffer
    if (desc.Info().meta_info.htile_addr) {
        // 4 bytes for every 8x8 tile, without the padding the surface may have.
        const u32 tiles_x = (desc.Info().size.width + 7) / 8;
        const u32 tiles_y = (desc.Info().size.height + 7) / 8;
        const u32 htile_size = tiles_x * tiles_y * 4;
        LinkMeta(image, MetaType::HTile, desc.Info().meta_info.htile_addr,
                 image.info.meta_info.htile_clear_mask, htile_size);
    }

    // If there is a stencil attachment, link depth and stencil.
    if (desc.Info().stencil_addr != 0) {
        const VAddr stencil_addr = desc.Info().stencil_addr;
        const u32 stencil_size = desc.Info().stencil_size;
        ImageId stencil_id{};
        const auto pick_stencil = [&](ImageId image_id, Image& image) {
            if (image.info.guest_address != stencil_addr) {
                return;
            }
            if (image.info.pixel_format == vk::Format::eUndefined ||
                Vulkan::LiverpoolToVK::IsFormatStencilCompatible(image.info.pixel_format)) {
                stencil_id = image_id;
            }
        };
        if (Speed::FirstShelf()) { // nhlport: only images that start at the address count
            ForEachImageStartingAt(stencil_addr, stencil_size, pick_stencil);
        } else {
            ForEachImageInRegion(stencil_addr, stencil_size, pick_stencil);
        }
        if (Speed::first_shelf_verify) [[unlikely]] {
            const ImageId full_id = stencil_id;
            stencil_id = {};
            ForEachImageStartingAt(stencil_addr, stencil_size, pick_stencil);
            if (stencil_id != full_id) {
                NoteShelfDifference("stencil", stencil_addr, stencil_size);
            }
            stencil_id = full_id;
        }
        if (!stencil_id) {
            ImageInfo info{};
            info.guest_address = desc.Info().stencil_addr;
            info.guest_size = desc.Info().stencil_size;
            info.size = desc.Info().size;
            stencil_id = TimedInsert([&] { return slot_images.Insert(instance, runtime, slot_image_views, info); });
            RegisterImage(stencil_id);
        }
        Image& stencil_image = slot_images[stencil_id];
        TouchImage(stencil_image);
        stencil_image.AssociateDepth(image_id, image.image_uid);
    }

    return image.FindView(desc.view_info, false);
}

void TextureCache::DumpImage(ImageId image_id) {
    auto& image = slot_images[image_id];
    const auto& info = image.info;
    const bool is_depth = !(image.aspect_mask & vk::ImageAspectFlagBits::eColor);
    const u32 width = info.size.width;
    const u32 height = info.size.height;
    const auto block = vk::blockExtent(info.pixel_format);
    const u32 bytes = is_depth ? width * height * 4
                               : (width / block[0]) * (height / block[1]) *
                                     vk::blockSize(info.pixel_format);
    auto& staging_pool = runtime.GetStagingPool();
    const auto staging =
        staging_pool.Request(bytes, VideoCore::MemoryType::HostCached, instance.StorageMinAlignment());
    const vk::BufferImageCopy copy = {
        .bufferOffset = staging.offset,
        .bufferRowLength = 0,
        .bufferImageHeight = 0,
        .imageSubresource =
            {
                .aspectMask = is_depth ? vk::ImageAspectFlagBits::eDepth : vk::ImageAspectFlagBits::eColor,
                .mipLevel = 0,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
        .imageOffset = {0, 0, 0},
        .imageExtent = {width, height, 1},
    };
    const std::array copies{copy};
    runtime.DownloadImage(&image, staging.buffer, copies);
    scheduler.Finish();
    staging.buffer->Invalidate(staging.offset, bytes);
    const auto path = Common::FS::GetUserPath(Common::FS::PathType::CapturesDir) /
                      fmt::format("img_{:#x}_{}x{}_{}_f{}.raw", info.guest_address, width, height,
                                  is_depth ? std::string("Depth32") : vk::to_string(info.pixel_format),
                                  VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed));
    Common::FS::IOFile file{path, Common::FS::FileAccessMode::Create};
    file.WriteSpan(std::span<const u8>{staging.mapped, bytes});
    LOG_WARNING(Render, "image dump: id {} {}x{} {} @ {:#x} -> {} ({} bytes)", image_id.index, width,
                height, vk::to_string(info.pixel_format), info.guest_address,
                path.string(), bytes);
}

bool TextureCache::SkipTargetFill(Image& image) {
    // Small targets cost next to nothing to upload and are the likeliest to carry values the game
    // keeps between frames (exposure, histories), so they are always filled.
    constexpr u64 MinBytes = 256_KB;
    const auto& info = image.info;
    // All three dirty bits are only set together on an image nothing has written to yet. Images
    // with more layers or mips stay on the normal path: the pass only covers one of them.
    // So do linear ones: they can be written back to game memory, zeros included.
    if ((image.flags & ImageFlagBits::Dirty) != ImageFlagBits::Dirty || image.binding.is_bound ||
        info.resources.levels != 1 || info.resources.layers != 1 || info.props.is_volume ||
        info.props.is_block || !info.props.is_tiled || info.guest_size < MinBytes) {
        return false;
    }
    const bool gpu_buffer = buffer_cache.IsRegionGpuModified(info.guest_address, info.guest_size);
    if (gpu_buffer && SkipTargetFillMode() < 2) {
        return false;
    }

    // Clear instead of leaving the contents undefined: a pass may not cover the whole target.
    // Both helpers drop the Dirty flags, otherwise the upload would only happen later.
    if (info.props.is_depth) {
        runtime.ClearDepthImage(&image);
    } else {
        runtime.ClearImage(&image, SubresourceRange{}, vk::ClearValue{});
    }
    if (UploadProf::on) {
        UploadProf::RecordSkip(VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed),
                               info.props.is_depth, gpu_buffer, info.guest_size);
    }
    return true;
}

void TextureCache::RefreshImage(Image& image, bool as_target) {
    const bool first_use = std::exchange(image.first_use, false);
    if (False(image.flags & ImageFlagBits::Dirty) || image.info.num_samples > 1) {
        return;
    }
    // nhlport stage 16b
    if (as_target && first_use && SkipTargetFillMode() != 0 && SkipTargetFill(image)) {
        return;
    }

    RENDERER_TRACE;
    TRACE_HINT(fmt::format("{:x}:{:x}", image.info.guest_address, image.info.guest_size));

    if (True(image.flags & ImageFlagBits::MaybeCpuDirty) &&
        False(image.flags & ImageFlagBits::CpuDirty)) {
        // The image size should be less than page size to be considered MaybeCpuDirty
        // So this calculation should be very uncommon and reasonably fast
        // For now we'll just check up to 64 first pixels
        const auto addr = std::bit_cast<u8*>(image.info.guest_address);
        const u32 w = std::min(image.info.size.width, u32(8));
        const u32 h = std::min(image.info.size.height, u32(8));

        const u32 s_w = image.info.props.is_block ? Common::DivCeil(w, 4u) : w;
        const u32 s_h = image.info.props.is_block ? Common::DivCeil(h, 4u) : h;
        const u32 size = s_w * s_h * (image.info.num_bits / 8);
        const u64 hash = XXH3_64bits(addr, size);
        if (image.hash == hash) {
            image.flags &= ~ImageFlagBits::MaybeCpuDirty;
            return;
        }
        image.hash = hash;
    }

    const u32 num_layers = image.info.resources.layers;
    const u32 num_mips = image.info.resources.levels;
    const bool is_gpu_modified = True(image.flags & ImageFlagBits::GpuModified);
    const bool is_gpu_dirty = True(image.flags & ImageFlagBits::GpuDirty);
    if ((is_gpu_modified || image.usage.render_target) &&
        VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
        VideoCore::Perf::DrawLog(fmt::format(
            "refresh f{} d{} id {} {}x{} {} @ {:#x} rt {} gpumod {} gpudirty {} cpudirty {} maybe {} src {}",
            VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed),
            VideoCore::Perf::draw_index.load(std::memory_order_relaxed), slot_images.GetSlotId(image).index,
            image.info.size.width, image.info.size.height, vk::to_string(image.info.pixel_format),
            image.info.guest_address, u32(image.usage.render_target), u32(is_gpu_modified), u32(is_gpu_dirty),
            u32(True(image.flags & ImageFlagBits::CpuDirty)),
            u32(True(image.flags & ImageFlagBits::MaybeCpuDirty)),
            buffer_cache.IsRegionGpuModified(image.info.guest_address, image.info.guest_size) ? "gpu-buffer"
                                                                                              : "guest-mem"));
    }

    SmallVector<vk::BufferImageCopy, 14> image_copies;
    for (u32 m = 0; m < num_mips; m++) {
        const u32 width = std::max(image.info.size.width >> m, 1u);
        const u32 height = std::max(image.info.size.height >> m, 1u);
        const u32 depth =
            image.info.props.is_volume ? std::max(image.info.size.depth >> m, 1u) : 1u;
        const auto [mip_size, mip_pitch, mip_height, mip_offset] = image.info.mips_layout[m];
        const u32 extent_width = mip_pitch ? std::min<u32>(mip_pitch, width) : width;
        const u32 extent_height = mip_height ? std::min<u32>(mip_height, height) : height;
        image_copies.push_back({
            .bufferOffset = mip_offset,
            .bufferRowLength = mip_pitch,
            .bufferImageHeight = mip_height,
            .imageSubresource{
                .aspectMask = image.aspect_mask & ~vk::ImageAspectFlagBits::eStencil,
                .mipLevel = m,
                .baseArrayLayer = 0,
                .layerCount = num_layers,
            },
            .imageOffset = {0, 0, 0},
            .imageExtent = {extent_width, extent_height, depth},
        });
    }

    if (image_copies.empty()) {
        image.flags &= ~ImageFlagBits::Dirty;
        return;
    }

    // nhlport stage 16a: describe the upload before the flags change (NHLPORT_UPLOAD_PROF=1).
    UploadProf::Upload prof{};
    u64 prof_t0 = 0;
    if (UploadProf::on) {
        prof.hint = UploadProf::hint;
        prof.first = image.upload_count++ == 0;
        prof.cpu_dirty = True(image.flags & ImageFlagBits::CpuDirty);
        prof.gpu_dirty = is_gpu_dirty;
        prof.gpu_buffer =
            buffer_cache.IsRegionGpuModified(image.info.guest_address, image.info.guest_size);
        prof.tiled = image.info.props.is_tiled;
        prof.width = image.info.size.width;
        prof.height = image.info.size.height;
        prof.layers = num_layers;
        prof.mips = num_mips;
        prof.format = static_cast<u32>(image.info.pixel_format);
        prof.format_name = vk::to_string(image.info.pixel_format);
        prof.address = image.info.guest_address;
        prof.bytes = image.info.guest_size;
        if (!prof.gpu_buffer) {
            // Read through the backing pages like the upload itself: no page faults, gaps are zero.
            constexpr u64 NumSamples = 64, SampleSize = 256;
            std::array<u8, NumSamples * SampleSize> samples{};
            auto* guest_memory = Core::Memory::Instance();
            const u64 stride = std::max<u64>(prof.bytes / NumSamples, SampleSize);
            for (u64 i = 0; i < NumSamples && i * stride < prof.bytes; ++i) {
                guest_memory->CopySparseMemory(prof.address + i * stride,
                                               samples.data() + i * SampleSize,
                                               std::min<u64>(SampleSize, prof.bytes - i * stride));
            }
            prof.sample_hash = XXH3_64bits(samples.data(), samples.size());
            prof.sample_zero = std::ranges::all_of(samples, [](u8 b) { return b == 0; });
        }
        UploadProf::alloc_ns = UploadProf::copy_ns = 0;
        prof_t0 = UploadProf::NowNs();
    }

    scheduler.EndRendering();

    const auto [in_buffer, in_offset] =
        buffer_cache.ObtainBufferForImage(image.info.guest_address, image.info.guest_size);
    const u64 prof_t1 = UploadProf::on ? UploadProf::NowNs() : 0;
    const auto [buffer, offset] = tile_manager.DetileImage(in_buffer, in_offset, image.info);
    const u64 prof_t2 = UploadProf::on ? UploadProf::NowNs() : 0;
    for (auto& copy : image_copies) {
        copy.bufferOffset += offset;
    }

    Diag::C::tc_refresh.fetch_add(1, std::memory_order_relaxed);
    Diag::C::tc_refresh_bytes.fetch_add(image.info.guest_size, std::memory_order_relaxed);
    if (VideoCore::Census::active) { // nhlport stage 12a
        ++VideoCore::Census::d_tex_uploads;
    }
    runtime.UploadImage(&image, buffer, image_copies);
    if (UploadProf::on) {
        const u64 prof_t3 = UploadProf::NowNs();
        prof.copy_ns = UploadProf::copy_ns;
        // Everything else before the detile: staging allocation, or the GPU-buffer lookup.
        prof.alloc_ns = prof_t1 - prof_t0 - std::min(prof.copy_ns, prof_t1 - prof_t0);
        prof.detile_ns = prof_t2 - prof_t1;
        prof.upload_ns = prof_t3 - prof_t2;
        UploadProf::Record(VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed),
                           std::move(prof));
    }
}

vk::Sampler TextureCache::GetSampler(const AmdGpu::Sampler& sharp,
                                     AmdGpu::BorderColorBuffer border_color_base,
                                     const bool is_depth) {
    // Compare and plain uses of one S# need separate samplers.
    const u64 hash = HashCombine(XXH3_64bits(&sharp, sizeof(sharp)), is_depth);
    const auto [it, new_sampler] = samplers.try_emplace(hash);
    if (new_sampler) {
        it->second = slot_samplers.Insert(instance, sharp, border_color_base, is_depth);
        Sampler& sampler = slot_samplers[it->second];
        sampler.hash = hash;
        sampler_lru_cache.Insert(sampler, gc_tick);
    }

    Sampler& sampler = slot_samplers[it->second];
    sampler_lru_cache.Touch(sampler, gc_tick);
    return sampler.Handle();
}

void TextureCache::RegisterImage(ImageId image_id) {
    Image& image = slot_images[image_id];
    ASSERT_MSG(False(image.flags & ImageFlagBits::Registered),
               "Trying to register an already registered image");
    image.flags |= ImageFlagBits::Registered;
    ++sync_generation;     // nhlport stage 11b
    VideoCore::Perf::tc_images.fetch_add(1, std::memory_order_relaxed);
    VideoCore::Perf::tc_created.fetch_add(1, std::memory_order_relaxed);
    if (VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
        const auto& i = image.info;
        VideoCore::Perf::DrawLog(fmt::format("tc+ f{} id {} {}x{}x{} {} mips {} layers {} depth {} @ {:#x} size {:#x} tile {:#x}",
                 VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed), image_id.index,
                 i.size.width, i.size.height, i.size.depth, vk::to_string(i.pixel_format),
                 i.resources.levels, i.resources.layers, u32(i.props.is_depth), i.guest_address,
                 i.guest_size, static_cast<u32>(i.tile_mode)));
    }
    total_used_memory += Common::AlignUp(image.info.guest_size, 1024);
    image_lru_cache.Insert(image, gc_tick);
    const auto& info = image.info;
    ASSERT_MSG((info.guest_address & 0xff) == 0, "Trying to register an unaligned image");
    std::unique_lock pt_lk{page_table_mutex};
    ForEachPage(info.guest_address, info.guest_size, [this, image_id, info](u64 page) {
        page_table[page].entries.emplace_back(BucketEntry{
            .key = u32(info.guest_address >> 8),
            .size = info.guest_size,
            .id = image_id,
        });
    });
}

void TextureCache::UnregisterImage(ImageId image_id) {
    Image& image = slot_images[image_id];
    ASSERT_MSG(True(image.flags & ImageFlagBits::Registered),
               "Trying to unregister an already unregistered image");
    image.flags &= ~ImageFlagBits::Registered;
    ++sync_generation;     // nhlport stage 11b
    VideoCore::Perf::tc_images.fetch_sub(1, std::memory_order_relaxed);
    if (VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
        const auto& i = image.info;
        const auto* req = static_cast<const ImageInfo*>(VideoCore::Perf::current_request);
        const std::string req_str =
            req ? fmt::format(" req {}x{} {} mips {} @ {:#x} size {:#x} tile {:#x} bind {}", req->size.width,
                              req->size.height, vk::to_string(req->pixel_format),
                              req->resources.levels, req->guest_address, req->guest_size,
                              static_cast<u32>(req->tile_mode), VideoCore::Perf::current_binding)
                : std::string{};
        VideoCore::Perf::DrawLog(fmt::format("tc- f{} id {} reason {} {}x{} {} mips {} layers {} depth {} @ {:#x} size {:#x} tile {:#x} gpumod {} idle {}{}",
                 VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed), image_id.index,
                 VideoCore::Perf::last_free_reason, i.size.width, i.size.height,
                 vk::to_string(i.pixel_format), i.resources.levels, i.resources.layers,
                 u32(i.props.is_depth), i.guest_address, i.guest_size, static_cast<u32>(i.tile_mode),
                 u32(True(image.flags & ImageFlagBits::GpuModified)),
                 scheduler.CurrentTick() - image.tick_accessed_last, req_str));
        VideoCore::Perf::last_free_reason = 0xffffffffu;
    }
    {
        std::scoped_lock lk{stale_aliases_mutex};
        stale_aliases.erase(image_id);
    }
    image_lru_cache.Free(image);
    total_used_memory -= Common::AlignUp(image.info.guest_size, 1024);
    std::unique_lock pt_lk{page_table_mutex};
    ForEachPage(image.info.guest_address, image.info.guest_size, [this, image_id](u64 page) {
        const auto page_it = page_table.find(page);
        ASSERT_MSG(page_it, "Unregistering unregistered page={:#x}", page << Traits::PAGE_BITS);
        auto& entries = page_it->entries;
        const auto vector_it = std::ranges::find(entries, image_id, &BucketEntry::id);
        ASSERT_MSG(vector_it != entries.end(), "Unregistering unregistered image in page={:#x}",
                   page << Traits::PAGE_BITS);
        entries.erase(vector_it);
    });
}

void TextureCache::TrackImage(ImageId image_id) {
    auto& image = slot_images[image_id];
    if (False(image.flags & ImageFlagBits::Registered) || image.streamed) {
        return;
    }
    const auto image_begin = image.info.guest_address;
    const auto image_end = image.info.guest_address + image.info.guest_size;
    if (image_begin == image.track_addr && image_end == image.track_addr_end) {
        return;
    }

    std::scoped_lock lk{image.mutex};
    if (image.IsUntracked()) {
        tracker.UpdatePageWatchers(image_begin, image.info.guest_size, PageOp::Track);
    } else {
        if (image_begin < image.track_addr) {
            tracker.UpdatePageWatchers(image_begin, image.track_addr - image_begin, PageOp::Track);
        }
        if (image.track_addr_end < image_end) {
            tracker.UpdatePageWatchers(image.track_addr_end, image_end - image.track_addr_end,
                                       PageOp::Track);
        }
    }
    image.track_addr = image_begin;
    image.track_addr_end = image_end;
}

void TextureCache::UntrackImage(ImageId image_id) {
    auto& image = slot_images[image_id];
    if (image.IsUntracked()) {
        return;
    }
    const auto addr = image.track_addr;
    const auto size = image.track_addr_end - image.track_addr;
    if (size != 0) {
        tracker.UpdatePageWatchers(addr, size, PageOp::Untrack);
    }
    image.track_addr = 0;
    image.track_addr_end = 0;
}

void TextureCache::UntrackImageHead(ImageId image_id) {
    auto& image = slot_images[image_id];
    const auto image_begin = image.info.guest_address;
    if (image.IsUntracked() || image_begin < image.track_addr) {
        return;
    }
    const auto addr = tracker.GetNextPageAddr(image_begin);
    const auto size = addr - image_begin;
    tracker.UpdatePageWatchers(image_begin, size, PageOp::Untrack);

    image.track_addr = addr;
    if (image.track_addr == image.track_addr_end) {
        // This image spans only 2 pages and both are modified,
        // but the image itself was not directly affected.
        // Cehck its hash later.
        MarkAsMaybeDirty(image_id, image);
    }
}

void TextureCache::UntrackImageTail(ImageId image_id) {
    auto& image = slot_images[image_id];
    const auto image_end = image.info.guest_address + image.info.guest_size;
    if (image.IsUntracked() || image.track_addr_end < image_end) {
        return;
    }
    ASSERT(image.track_addr_end != 0);
    const auto addr = tracker.GetPageAddr(image_end);
    const auto size = image_end - addr;
    image.track_addr_end = addr;
    if (image.track_addr == image.track_addr_end) {
        // This image spans only 2 pages and both are modified,
        // but the image itself was not directly affected.
        // Cehck its hash later.
        MarkAsMaybeDirty(image_id, image);
    }
    tracker.UpdatePageWatchers(addr, size, PageOp::Untrack);
}

void TextureCache::GarbageCollectImages() {
    if (instance.CanReportMemoryUsage()) {
        total_used_memory = instance.GetDeviceMemoryUsage();
    }
    if (total_used_memory < trigger_gc_memory) {
        return;
    }
    bool pressured = false;
    bool aggresive = false;
    u64 ticks_to_destroy = 0;
    size_t num_deletions = 0;

    const auto configure = [&](bool allow_aggressive) {
        pressured = total_used_memory >= pressure_gc_memory;
        aggresive = allow_aggressive && total_used_memory >= critical_gc_memory;
        ticks_to_destroy = aggresive ? 160 : pressured ? 80 : 16;
        ticks_to_destroy = std::min(ticks_to_destroy, gc_tick);
        num_deletions = aggresive ? 40 : pressured ? 20 : 10;
    };
    const auto clean_up = [&](Image& image) {
        if (num_deletions == 0) {
            return true;
        }
        const bool download = image.SafeToDownload();
        const bool tiled = image.info.IsTiled();
        if (tiled && download) {
            // This is a workaround for now. We can't handle non-linear image downloads.
            return false;
        }
        if (download && !pressured) {
            return false;
        }
        --num_deletions;
        const auto image_id = slot_images.GetSlotId(image);
        if (download) {
            DownloadImageMemory(image_id);
        }
        VideoCore::Perf::NoteFree(VideoCore::Perf::FreeGc);
        FreeImage(image_id);
        if (total_used_memory < critical_gc_memory) {
            if (aggresive) {
                num_deletions >>= 2;
                aggresive = false;
                return false;
            }
            if (pressured && total_used_memory < pressure_gc_memory) {
                num_deletions >>= 1;
                pressured = false;
            }
        }
        return false;
    };

    // Try to remove anything old enough and not high priority.
    configure(false);
    image_lru_cache.ForEachItemBelow(gc_tick - ticks_to_destroy, clean_up);

    if (total_used_memory >= critical_gc_memory) {
        // If we are still over the critical limit, run an aggressive GC
        configure(true);
        image_lru_cache.ForEachItemBelow(gc_tick - ticks_to_destroy, clean_up);
    }
}

void TextureCache::NoteStaleAlias(ImageId image_id) {
    std::scoped_lock lk{stale_aliases_mutex};
    stale_aliases.insert(image_id);
}

void TextureCache::CollectStaleAliases() {
    SmallVector<ImageId, 16> superseded;
    {
        std::scoped_lock lk{stale_aliases_mutex};
        const u64 tick = scheduler.CurrentTick();
        for (const ImageId image_id : stale_aliases) {
            const Image& image = slot_images[image_id];
            if (tick - image.tick_accessed_last <= NUM_FRAMES_BEFORE_REMOVAL) {
                continue;
            }
            bool newer = false;
            ForEachImageWithAddress(image.info.guest_address, [&](ImageId other_id, Image& other) {
                newer |= other_id != image_id &&
                         other.info.guest_address == image.info.guest_address &&
                         other.tick_accessed_last > image.tick_accessed_last;
            });
            if (newer) {
                superseded.push_back(image_id);
            }
        }
    }
    for (const ImageId image_id : superseded) {
        VideoCore::Perf::NoteFree(VideoCore::Perf::FreePoolAlias);
        FreeImage(image_id);
    }
}

void TextureCache::GarbageCollectSamplers() {
    total_used_samplers = samplers.size();
    if (total_used_samplers < trigger_gc_samplers) {
        return;
    }
    bool pressured = false;
    bool aggresive = false;
    u64 ticks_to_destroy = 0;
    size_t num_deletions = 0;

    const auto configure = [&](bool allow_aggressive) {
        pressured = total_used_samplers >= pressure_gc_samplers;
        aggresive = allow_aggressive && total_used_samplers >= critical_gc_samplers;
        ticks_to_destroy = aggresive ? 160 : pressured ? 80 : 16;
        ticks_to_destroy = std::min(ticks_to_destroy, gc_tick);
        num_deletions = aggresive ? 40 : pressured ? 20 : 10;
    };
    const auto clean_up = [&](Sampler& sampler) {
        if (num_deletions == 0) {
            return true;
        }
        --num_deletions;
        sampler_lru_cache.Free(sampler);
        samplers.erase(sampler.hash);
        const auto sampler_id = slot_samplers.GetSlotId(sampler);
        slot_samplers.Erase(sampler_id);
        return false;
    };

    // Try to remove anything old enough and not high priority.
    configure(false);
    sampler_lru_cache.ForEachItemBelow(gc_tick - ticks_to_destroy, clean_up);

    if (total_used_samplers >= critical_gc_samplers) {
        // If we are still over the critical limit, run an aggressive GC
        configure(true);
        sampler_lru_cache.ForEachItemBelow(gc_tick - ticks_to_destroy, clean_up);
    }
}

// nhlport: every ~20 s write a breakdown of what the texture cache is holding (written to
// nhl24_vkfail.txt): totals per kind of image, size buckets, and the 12 largest images.
void TextureCache::LogCacheBreakdown() {
    struct Row {
        u64 bytes;
        u64 real;
        u64 usage;
        u32 w, h, d, layers, levels, samples;
        std::string fmt;
        bool tiled, gpu_mod, depth, block;
        u64 age;
    };
    std::vector<Row> rows;
    struct Cat {
        u64 bytes = 0;
        u64 n = 0;
    } depth_c, block_c, rt_c, tex_c, stuck_c, old_c;
    u64 total = 0;
    u64 backing_count = 0, multi_backing = 0;
    u64 real_total = 0, real_depth = 0, real_block = 0, real_rt = 0, real_tex = 0;
    u64 bucket_bytes[5] = {};
    u64 bucket_n[5] = {};
    const u64 now = scheduler.CurrentTick();
    image_lru_cache.ForEachItemBelow(gc_tick + 1, [&](Image& image) {
        const u64 sz = Common::AlignUp(image.info.guest_size, 1024);
        const u64 age = now - image.tick_accessed_last;
        const bool gpu_mod = True(image.flags & ImageFlagBits::GpuModified);
        const bool tiled = image.info.IsTiled();
        total += sz;
        u64 real = 0;
        for (const auto& bi : image.backing_images) {
            real += static_cast<u64>(bi.image.size_bytes);
            ++backing_count;
        }
        multi_backing += image.backing_images.size() > 1 ? real : 0;
        real_total += real;
        (image.info.props.is_depth ? real_depth
         : image.info.props.is_block ? real_block
         : gpu_mod                   ? real_rt
                                     : real_tex) += real;
        Cat& c = image.info.props.is_depth ? depth_c
                 : image.info.props.is_block ? block_c
                 : gpu_mod                   ? rt_c
                                             : tex_c;
        c.bytes += sz;
        ++c.n;
        if (image.SafeToDownload() && tiled) {
            stuck_c.bytes += sz;
            ++stuck_c.n;
        }
        if (age > 160) {
            old_c.bytes += sz;
            ++old_c.n;
        }
        const int b = sz < (1u << 20) ? 0 : sz < (4u << 20) ? 1 : sz < (16u << 20) ? 2
                      : sz < (64u << 20) ? 3 : 4;
        bucket_bytes[b] += sz;
        ++bucket_n[b];
        rows.push_back({sz, real, image.backing ? static_cast<u64>(static_cast<VkImageUsageFlags>(image.backing->image.image_ci.usage)) : 0,
                        image.info.size.width, image.info.size.height, image.info.size.depth,
                        image.info.resources.layers, image.info.resources.levels,
                        image.info.num_samples, vk::to_string(image.info.pixel_format), tiled,
                        gpu_mod, static_cast<bool>(image.info.props.is_depth),
                        static_cast<bool>(image.info.props.is_block), age});
        return false;
    });
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.real > b.real; });
    FILE* f = std::fopen("nhl24_vkfail.txt", "a");
    if (!f) {
        return;
    }
    const auto mb = [](u64 v) { return static_cast<unsigned long long>(v >> 20); };
    std::fprintf(f,
                 "texcache t=%lld: total %llu MB in %zu imgs | depth %llu MB (%llu) | "
                 "block-compressed %llu MB (%llu) | gpu-written color %llu MB (%llu) | other color "
                 "%llu MB (%llu) | never-freed(tiled+gpu-mod) %llu MB (%llu) | not used for >160 "
                 "ticks %llu MB (%llu)\n",
                 static_cast<long long>(std::time(nullptr)), mb(total), rows.size(),
                 mb(depth_c.bytes), static_cast<unsigned long long>(depth_c.n), mb(block_c.bytes),
                 static_cast<unsigned long long>(block_c.n), mb(rt_c.bytes),
                 static_cast<unsigned long long>(rt_c.n), mb(tex_c.bytes),
                 static_cast<unsigned long long>(tex_c.n), mb(stuck_c.bytes),
                 static_cast<unsigned long long>(stuck_c.n), mb(old_c.bytes),
                 static_cast<unsigned long long>(old_c.n));
    std::fprintf(f, "  size buckets: <1MB %llu MB (%llu) | 1-4MB %llu MB (%llu) | 4-16MB %llu MB "
                    "(%llu) | 16-64MB %llu MB (%llu) | >64MB %llu MB (%llu)\n",
                 mb(bucket_bytes[0]), static_cast<unsigned long long>(bucket_n[0]),
                 mb(bucket_bytes[1]), static_cast<unsigned long long>(bucket_n[1]),
                 mb(bucket_bytes[2]), static_cast<unsigned long long>(bucket_n[2]),
                 mb(bucket_bytes[3]), static_cast<unsigned long long>(bucket_n[3]),
                 mb(bucket_bytes[4]), static_cast<unsigned long long>(bucket_n[4]));
    {
        // nhlport: once, ~1 minute into the run, dump every VMA block/allocation (JSON) so the
        // non-image memory can be identified (nhl24_vma.json).
        static int dumps = 0;
        static const auto start = std::chrono::steady_clock::now();
        const auto since = std::chrono::steady_clock::now() - start;
        if ((dumps == 0 && since > std::chrono::seconds(70)) ||
            (dumps == 1 && since > std::chrono::seconds(300))) {
            const char* fname = dumps == 0 ? "nhl24_vma.json" : "nhl24_vma_2.json";
            ++dumps;
            char* json = nullptr;
            vmaBuildStatsString(instance.GetAllocator(), &json, VK_TRUE);
            if (json) {
                if (FILE* jf = std::fopen(fname, "wb")) {
                    std::fwrite(json, 1, std::strlen(json), jf);
                    std::fclose(jf);
                }
                vmaFreeStatsString(instance.GetAllocator(), json);
            }
        }
    }
    {
        VmaTotalStatistics vma{};
        vmaCalculateStatistics(instance.GetAllocator(), &vma);
        std::fprintf(f, "  total time creating images so far: %.2f s\n", g_img_create_total_ns.load() / 1e9);
        std::fprintf(f, "  driver-reported device memory in use: %llu MB | VMA total: %llu MB in blocks, "
                        "%llu MB in %u allocations\n",
                     mb(instance.GetDeviceMemoryUsage()),
                     mb(vma.total.statistics.blockBytes), mb(vma.total.statistics.allocationBytes),
                     vma.total.statistics.allocationCount);
        for (u32 h = 0; h < VK_MAX_MEMORY_HEAPS; ++h) {
            if (vma.memoryHeap[h].statistics.blockBytes > 0) {
                std::fprintf(f, "    VMA heap %u: blocks %llu MB, allocations %llu MB (%u)\n", h,
                             mb(vma.memoryHeap[h].statistics.blockBytes),
                             mb(vma.memoryHeap[h].statistics.allocationBytes),
                             vma.memoryHeap[h].statistics.allocationCount);
            }
        }
    }
    std::fprintf(f, "  REAL Vulkan size of images: total %llu MB | depth %llu | block-compressed %llu | "
                    "gpu-written color %llu | other color %llu (guest-layout total %llu MB) | backing images %llu, images with >1 backing hold %llu MB\n",
                 mb(real_total), mb(real_depth), mb(real_block), mb(real_rt), mb(real_tex), mb(total),
                 static_cast<unsigned long long>(backing_count), mb(multi_backing));
    for (size_t k = 0; k < rows.size() && k < 12; ++k) {
        const Row& r = rows[k];
        std::fprintf(f, "  #%zu real %llu MB (guest %llu MB) usage 0x%llx %ux%ux%u layers %u levels %u samples %u %s %s%s%s%s age %llu\n",
                     k + 1, mb(r.real), mb(r.bytes), static_cast<unsigned long long>(r.usage), r.w, r.h, r.d, r.layers, r.levels, r.samples,
                     r.fmt.c_str(), r.tiled ? "tiled " : "linear ", r.gpu_mod ? "gpu-written " : "",
                     r.depth ? "depth " : "", r.block ? "bc " : "",
                     static_cast<unsigned long long>(r.age));
    }
    std::fclose(f);
}

void TextureCache::RunGarbageCollector() {
    CollectStaleAliases();
    {
        const u64 ns = g_img_create_ns.exchange(0);
        const u64 cnt = g_img_create_n.exchange(0);
        if (NhlDiag() && ns > 8'000'000) {
            if (FILE* f = std::fopen("nhl24_vkfail.txt", "a")) {
                static const auto t_start = std::chrono::steady_clock::now();
                std::fprintf(f, "img burst: t=%.2f s, %llu images created in %.1f ms\n",
                             std::chrono::duration<double>(std::chrono::steady_clock::now() - t_start).count(),
                             static_cast<unsigned long long>(cnt), ns / 1e6);
                std::fclose(f);
            }
        }
    }
    {
        static auto last_log = std::chrono::steady_clock::now();
        const auto t = std::chrono::steady_clock::now();
        if (NhlDiag() && t - last_log > std::chrono::seconds(20)) {
            last_log = t;
            LogCacheBreakdown();
        }
    }
    GarbageCollectImages();
    GarbageCollectSamplers();
    ++gc_tick;
}

// nhlport: NHL 24 (Frostbite) hands the same CMASK / HTILE memory to several render targets
// that alias each other in its transient pool (e.g. the 1080p UI target and a scene-sized
// GBuffer target at one base address). Upstream erased the metadata entry whenever ANY image
// naming it was deleted and re-created it as "all slices cleared" on the next bind, so the
// surviving target was wiped by a spurious loadOp CLEAR in the middle of its pass (team-select
// menu: the UI backdrop vanished for one frame and the blurred arena showed through).
// NHLPORT_META_ERASE=1 restores the upstream behaviour for comparison.
static bool MetaEraseLegacy() {
    static const bool legacy = [] {
        const char* env = std::getenv("NHLPORT_META_ERASE");
        return env && env[0] == '1';
    }();
    return legacy;
}

VAddr& TextureCache::MetaLink(Image& image, MetaType type) {
    switch (type) {
    case MetaType::CMask:
        return image.meta_links.cmask;
    case MetaType::FMask:
        return image.meta_links.fmask;
    case MetaType::HTile:
    default:
        return image.meta_links.htile;
    }
}

void TextureCache::LinkMeta(Image& image, MetaType type, VAddr address, s32 initial_clear_mask,
                            u32 size) {
    VAddr& link = MetaLink(image, type);
    const bool new_link = link != address;
    if (new_link && link != 0) {
        // The image moved to another metadata surface: give the old reference back first.
        UnlinkMeta(image, type);
    }
    auto [it, inserted] =
        surface_metas.try_emplace(address, MetaDataInfo{.type = type, .clear_mask = initial_clear_mask});
    if (inserted) {
        ++sync_generation; // nhlport stage 11b: IsMeta(address) changed
    }
    it->second.size = size;
    if (new_link) {
        // Counted through image.meta_links rather than info.meta_info: the latter already holds
        // the address for images created from the colour / depth buffer registers, which left
        // their first link uncounted (refs 0) and let the deletion of any one owner erase the
        // entry, exactly the upstream behaviour the refcount was meant to replace.
        link = address;
        ++it->second.refs;
    }
    if (inserted || new_link) {
        const auto& i = image.info;
        it->second.owner = fmt::format("{}x{} {} mips {} layers {} @ {:#x}{}", i.size.width,
                                       i.size.height, vk::to_string(i.pixel_format),
                                       i.resources.levels, i.resources.layers, i.guest_address,
                                       image.usage.depth_target ? " (depth)" : "");
    }
    // Mirror the address into the image info like upstream did (diagnostics only).
    switch (type) {
    case MetaType::CMask:
        image.info.meta_info.cmask_addr = address;
        break;
    case MetaType::FMask:
        image.info.meta_info.fmask_addr = address;
        break;
    case MetaType::HTile:
        image.info.meta_info.htile_addr = address;
        break;
    }
    if (VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
        const u64 frame = VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed);
        if (inserted) {
            VideoCore::Perf::DrawLog(fmt::format("meta-new f{} @ {:#x} type {} clear_mask {:#x}",
                                                 frame, address, static_cast<u32>(type),
                                                 static_cast<u32>(initial_clear_mask)));
        }
        if (new_link) {
            VideoCore::Perf::DrawLog(fmt::format("meta-link f{} @ {:#x} type {} refs {} image @ {:#x}",
                                                 frame, address, static_cast<u32>(type),
                                                 it->second.refs, image.info.guest_address));
        }
    }
}

void TextureCache::DropMeta(VAddr address) {
    const auto it = surface_metas.find(address);
    if (it == surface_metas.end()) {
        return;
    }
    // Take the references back first, so deleting one of these images later can't release an
    // entry that a new image created at the same address.
    const MetaType type = it->second.type;
    image_lru_cache.ForEachItemBelow(gc_tick + 1, [&](Image& image) {
        VAddr& link = MetaLink(image, type);
        if (link == address) {
            link = 0;
        }
    });
    surface_metas.erase(it);
    ++sync_generation; // IsMeta(address) changed
}

void TextureCache::UnlinkMeta(Image& image, MetaType type) {
    VAddr& link = MetaLink(image, type);
    if (link == 0) {
        return;
    }
    const VAddr address = link;
    link = 0;
    UnlinkMeta(address);
}

void TextureCache::UnlinkMeta(VAddr address) {
    auto it = surface_metas.find(address);
    if (it == surface_metas.end()) {
        return;
    }
    if (it->second.refs > 0) {
        --it->second.refs;
    }
    const bool erase = MetaEraseLegacy() || it->second.refs == 0;
    if (VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
        VideoCore::Perf::DrawLog(fmt::format("meta-unlink f{} @ {:#x} refs {} clear_mask {:#x} erase {}",
                                             VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed),
                                             address, it->second.refs,
                                             static_cast<u32>(it->second.clear_mask), u32(erase)));
    }
    if (erase) {
        surface_metas.erase(it);
        ++sync_generation; // nhlport stage 11b: IsMeta(address) changed
    }
}

void TextureCache::DeleteImage(ImageId image_id) {
    Image& image = slot_images[image_id];
    ASSERT_MSG(image.IsUntracked(), "Image was not untracked");
    ASSERT_MSG(False(image.flags & ImageFlagBits::Registered), "Image was not unregistered");

    // Give back the references this image holds on its metadata surfaces; the entry is erased
    // with the last owner (see LinkMeta). Images that name a metadata address in info.meta_info
    // but were never bound as a target hold no reference and must not touch the entry.
    UnlinkMeta(image, MetaType::CMask);
    UnlinkMeta(image, MetaType::FMask);
    UnlinkMeta(image, MetaType::HTile);

    {
        std::unique_lock lk{download_images_mutex};
        if (download_images.contains(image_id)) {
            download_images.erase(image_id);
        }
    }

    // Reclaim image and any image views it references.
    scheduler.DeferOperation([this, image_id] {
        Image& image = slot_images[image_id];
        for (auto& backing : image.backing_images) {
            for (const ImageViewId image_view_id : backing.image_view_ids) {
                slot_image_views.Erase(image_view_id);
            }
        }
        slot_images.Erase(image_id);
    });
}

} // namespace VideoCore
