// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdio>
#include <algorithm>
#include <atomic>
#include <bit>
#include <mutex>
#include <string>
#include <vector>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <magic_enum/magic_enum.hpp>

#include "common/diag_log.h"
#include "common/alignment.h"
#include "common/thread.h"
#include "core/debug_state.h"
#include "core/memory.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/perf_counters.h"
#include "video_core/draw_census.h" // nhlport stage 12a
#include "video_core/upload_prof.h" // nhlport stage 16a
#include "video_core/buffer_cache/memory_tracker.h"
#include "video_core/buffer_cache/region_definitions.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/texture_cache.h"

#include <vk_mem_alloc.h>
#include <xxhash.h>

namespace VideoCore {

static constexpr size_t GDS_BUFFER_SIZE = 64_KB;
static constexpr size_t STREAM_BUFFER_SIZE = 128_MB;

// nhlport stage 13a: readback counters, off unless NHLPORT_RB_PROF=1. One log line every 10 s
// ("rb13a:") with readbacks by path and wait times, plus the top fault pages ("rb13a top:").
namespace {
struct RbCounters {
    std::atomic<u64> calls, guest_ok, guest_empty, guest_open, fb_arena, fb_unknown, flush_only,
        open_again, gpu_path, guest_us, guest_fence_us, guest_bytes, gpu_pickup_us, gpu_run_us;
};
RbCounters rb_cnt{};
const bool rb_prof = [] {
    const char* v = std::getenv("NHLPORT_RB_PROF");
    return !v || !*v || v[0] == '1'; // default on; NHLPORT_RB_PROF=0 turns it off
}();
std::atomic<u64> rb_last_log_us{0};
struct RbPageStat {
    u64 calls{}, guest{}, bytes{}, same_frame{}, last_frame{~u64{0}};
};
std::mutex rb_census_mutex;
absl::flat_hash_map<u64, RbPageStat> rb_census; ///< key = faulting 4 KB page

u64 RbNowUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
void RbAdd(std::atomic<u64>& c, u64 v = 1) {
    if (rb_prof) {
        c.fetch_add(v, std::memory_order_relaxed);
    }
}
void RbCensus(VAddr addr, bool guest, u64 bytes) {
    if (!rb_prof) {
        return;
    }
    const u64 frame = VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed);
    std::scoped_lock lk{rb_census_mutex};
    auto& s = rb_census[addr & ~u64{0xFFF}];
    ++s.calls;
    s.guest += guest ? 1 : 0;
    s.bytes += bytes;
    s.same_frame += s.last_frame == frame ? 1 : 0;
    s.last_frame = frame;
}
void RbMaybeLog(u32 mode) {
    if (!rb_prof) {
        return;
    }
    const u64 now = RbNowUs();
    u64 last = rb_last_log_us.load(std::memory_order_relaxed);
    if (last == 0) {
        rb_last_log_us.compare_exchange_strong(last, now);
        return;
    }
    if (now - last < 10'000'000 || !rb_last_log_us.compare_exchange_strong(last, now)) {
        return;
    }
    const auto x = [](std::atomic<u64>& c) { return c.exchange(0, std::memory_order_relaxed); };
    const u64 calls = x(rb_cnt.calls), ok = x(rb_cnt.guest_ok), empty = x(rb_cnt.guest_empty),
              open = x(rb_cnt.guest_open), fba = x(rb_cnt.fb_arena), fbu = x(rb_cnt.fb_unknown),
              flush = x(rb_cnt.flush_only), again = x(rb_cnt.open_again), gpu = x(rb_cnt.gpu_path),
              gus = x(rb_cnt.guest_us), gfus = x(rb_cnt.guest_fence_us),
              gbytes = x(rb_cnt.guest_bytes), pick = x(rb_cnt.gpu_pickup_us),
              run = x(rb_cnt.gpu_run_us);
    LOG_INFO(Render,
             "rb13a: mode {} 10 s: calls {} | guest ok {} (empty {}) {} KB, {} ms in guest path "
             "(fence {} ms) | open {} -> flush-only {} (still open {}) | fallback arena {} "
             "unknown-tick {} | GPU-thread path {}: pickup {} ms, run {} ms (avg {} us)",
             mode, calls, ok, empty, gbytes >> 10, gus / 1000, gfus / 1000, open, flush, again,
             fba, fbu, gpu, pick / 1000, run / 1000, gpu ? run / gpu : 0);
    std::vector<std::pair<u64, RbPageStat>> top;
    {
        std::scoped_lock lk{rb_census_mutex};
        top.assign(rb_census.begin(), rb_census.end());
        rb_census.clear();
    }
    std::ranges::sort(top, [](const auto& a, const auto& b) { return a.second.calls > b.second.calls; });
    std::string line;
    for (size_t i = 0; i < top.size() && i < 10; ++i) {
        const auto& [page, s] = top[i];
        line += fmt::format(" [{:#x}: {} calls, guest {}, {} KB, same-frame {}]", page, s.calls,
                            s.guest, s.bytes >> 10, s.same_frame);
    }
    LOG_INFO(Render, "rb13a top: {} pages{}", top.size(), line);
}
} // namespace

static constexpr auto ARENA_USAGE =
    vk::BufferUsageFlagBits::eTransferSrc | vk::BufferUsageFlagBits::eTransferDst |
    vk::BufferUsageFlagBits::eUniformBuffer | vk::BufferUsageFlagBits::eStorageBuffer |
    vk::BufferUsageFlagBits::eIndexBuffer | vk::BufferUsageFlagBits::eVertexBuffer |
    vk::BufferUsageFlagBits::eIndirectBuffer | vk::BufferUsageFlagBits::eShaderDeviceAddress;

std::optional<u32> FindMemoryType(const vk::PhysicalDeviceMemoryProperties& properties,
                                  vk::MemoryPropertyFlags wanted, u32 memory_type_bits) {
    for (u32 i = 0; i < properties.memoryTypeCount; ++i) {
        if (((memory_type_bits >> i) & 1) == 0) {
            continue;
        }
        const auto flags = properties.memoryTypes[i].propertyFlags;
        if ((flags & wanted) == wanted) {
            return i;
        }
    }
    return std::nullopt;
}

BufferCache::BufferCache(const Vulkan::Instance& instance_, Vulkan::Scheduler& scheduler_,
                         Vulkan::Runtime& runtime_, AmdGpu::Liverpool* liverpool_,
                         TextureCache& texture_cache_, PageManager& tracker)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_},
      staging_pool{runtime_.GetStagingPool()}, liverpool{liverpool_},
      memory{Core::Memory::Instance()}, texture_cache{texture_cache_},
      memory_tracker{std::make_unique<MemoryTracker>(tracker)},
      stream_buffer{instance, scheduler, MemoryType::Stream, STREAM_BUFFER_SIZE},
      gds_buffer{instance, 0, GDS_BUFFER_SIZE, MemoryType::Stream, "GDS Buffer"},
      transfer_semaphore{instance}, memory_semaphore{instance} {
    // nhlport: readback copies on a second queue (NHLPORT_READBACK_DRAIN=1 restores Finish()).
    {
        const char* env = std::getenv("NHLPORT_READBACK_DRAIN");
        transfer_readbacks = !(env && env[0] == '1');
        if (transfer_readbacks) {
            const vk::CommandPoolCreateInfo pool_ci = {
                .flags = vk::CommandPoolCreateFlagBits::eTransient |
                         vk::CommandPoolCreateFlagBits::eResetCommandBuffer,
                .queueFamilyIndex = instance.GetTransferQueueFamilyIndex(),
            };
            auto [pool_result, pool] = instance.GetDevice().createCommandPoolUnique(pool_ci);
            ASSERT_MSG(pool_result == vk::Result::eSuccess, "Failed to create transfer pool: {}",
                       vk::to_string(pool_result));
            transfer_pool = std::move(pool);
            const vk::CommandBufferAllocateInfo alloc_info = {
                .commandPool = *transfer_pool,
                .level = vk::CommandBufferLevel::ePrimary,
                .commandBufferCount = 1,
            };
            const auto alloc_result =
                instance.GetDevice().allocateCommandBuffers(&alloc_info, &transfer_cmdbuf);
            ASSERT_MSG(alloc_result == vk::Result::eSuccess, "Failed to allocate transfer cmdbuf");
            LOG_INFO(
                Render, "Readbacks use {} (per-range submission waits)",
                instance.GetTransferQueueFamilyIndex() != instance.GetGraphicsQueueFamilyIndex()
                    ? "a separate copy/compute engine"
                    : (instance.HasTransferQueue() ? "the transfer queue" : "the graphics queue"));
            // nhlport stage 13a
            // Safe default: mode 2 (tested stable). Set NHLPORT_RB_GUEST=0 to turn it off.
            if (const char* rb = std::getenv("NHLPORT_RB_GUEST"); rb && *rb) {
                rb_guest_mode = (rb[0] == '1' || rb[0] == '2') ? static_cast<u32>(rb[0] - '0') : 0u;
            } else {
                rb_guest_mode = 2;
            }
        }
        LOG_INFO(Render, "nhlport stage 13a: guest-thread readbacks mode {} (NHLPORT_RB_GUEST), counters {}",
                 rb_guest_mode, rb_prof ? "on" : "off");
    }
    const auto queue_families = instance.GetBufferQueueFamilies();
    const vk::BufferCreateInfo probe_ci = {
        .flags =
            vk::BufferCreateFlagBits::eSparseBinding | vk::BufferCreateFlagBits::eSparseResidency,
        .size = ARENA_PAGE_SIZE,
        .usage = ARENA_USAGE,
        .sharingMode =
            queue_families.size() > 1 ? vk::SharingMode::eConcurrent : vk::SharingMode::eExclusive,
        .queueFamilyIndexCount = static_cast<u32>(queue_families.size()),
        .pQueueFamilyIndices = queue_families.data(),
    };
    const vk::DeviceBufferMemoryRequirements req_info = {
        .pCreateInfo = &probe_ci,
    };
    const auto device = instance.GetDevice();
    const auto reqs = device.getBufferMemoryRequirements(req_info).memoryRequirements;
    block_size = Common::AlignUp(std::max<u64>(reqs.alignment, MIN_BLOCK_SIZE), reqs.alignment);
    ASSERT_MSG(std::popcount(block_size) == 1, "Sparse block size {} is not a power of 2",
               block_size);
    block_shift = std::bit_width(block_size) - 1;
    blocks_per_arena_page = ARENA_PAGE_SIZE / block_size;
    blocks_per_arena_page_shift = ARENA_PAGE_BITS - block_shift;
    arena_memory_type_index =
        FindMemoryType(instance.GetMemoryProperties(), vk::MemoryPropertyFlagBits::eDeviceLocal,
                       reqs.memoryTypeBits)
            .value();
    // nhlport: remember what we need to fall back to system memory later.
    arena_memory_type_bits = reqs.memoryTypeBits;
    {
        const auto& props = instance.GetMemoryProperties();
        for (u32 i = 0; i < props.memoryTypeCount; ++i) {
            const auto flags = props.memoryTypes[i].propertyFlags;
            if ((reqs.memoryTypeBits & (1u << i)) &&
                (flags & vk::MemoryPropertyFlagBits::eHostVisible) &&
                !(flags & vk::MemoryPropertyFlagBits::eDeviceLocal)) {
                arena_fallback_memory_type_index = i;
                break;
            }
        }
    }

    // nhlport: NHL 24 fills VRAM with textures, and a later vkAllocateMemory for arena backing
    // (even 128 KB) then fails with ErrorOutOfDeviceMemory and kills the game. Reserve a pool
    // now, while VRAM is still free, and hand out pieces of it later. NHLPORT_ARENA_POOL_MB
    // changes the size (default 0 = off (it was only needed before the staging-buffer fix)).
    {
        u64 pool_mb = 0;
        if (const char* env = std::getenv("NHLPORT_ARENA_POOL_MB")) {
            pool_mb = std::strtoull(env, nullptr, 10);
        }
        if (pool_mb > 0) {
            const vk::MemoryAllocateFlagsInfo pool_flags = {
                .flags = vk::MemoryAllocateFlagBits::eDeviceAddress,
            };
            const vk::MemoryAllocateInfo pool_info = {
                .pNext = &pool_flags,
                .allocationSize = pool_mb << 20,
                .memoryTypeIndex = arena_memory_type_index,
            };
            auto pool_result = instance.GetDevice().allocateMemory(pool_info);
            if (pool_result.result == vk::Result::eSuccess) {
                arena_pool = pool_result.value;
                arena_pool_size = pool_info.allocationSize;
            } else {
                LOG_WARNING(Render, "nhlport: could not reserve {} MB arena pool: {}", pool_mb,
                            vk::to_string(pool_result.result));
            }
        }
    }

    const u64 bda_pagetable_size =
        (blocks_per_arena_page * NUM_ARENA_PAGES) * sizeof(vk::DeviceAddress);
    fault_manager = std::make_unique<FaultManager>(instance, scheduler, *this, block_shift,
                                                   blocks_per_arena_page * NUM_ARENA_PAGES);
    bda_pagetable_buffer = std::make_unique<Buffer>(
        instance, 0, bda_pagetable_size, MemoryType::DeviceLocal, "BDA Page Table Buffer");
    runtime.FillBuffer(bda_pagetable_buffer.get(), 0u, bda_pagetable_size, 0u);
}

BufferCache::~BufferCache() = default;

void BufferCache::TickFrame() {
    if (std::exchange(fault_process_pending, false)) {
        fault_manager->ProcessFaultBuffer();
    }
}

void BufferCache::InvalidateMemory(VAddr device_addr, u64 size, bool assume_locks) {
    if (VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
        VideoCore::Perf::DrawLog(fmt::format(
            "buf-inval f{} addr {:#x} size {:#x} gpumod {} thread {}",
            VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed), device_addr, size,
            IsRegionGpuModified(device_addr, size) ? 1 : 0, Common::GetCurrentThreadName()));
    }
    memory_tracker->InvalidateRegion(device_addr, size, [this, device_addr, size, assume_locks] {
        ReadMemory(device_addr, size, true, assume_locks);
    });
}

void BufferCache::ReadMemory(VAddr device_addr, u64 size, bool is_write, bool assume_locks) {
    // nhlport: which guest regions force GPU->CPU readbacks (first 40, then every 1000th)
    {
        static std::atomic<u64> count{0};
        const u64 n = count.fetch_add(1, std::memory_order_relaxed);
        if (n < 40 || n % 1000 == 0) {
            LOG_INFO(Render, "readback #{}: addr {:#x} size {:#x} {} thread {} pm4 {:#x}", n, device_addr,
                     size, is_write ? "cpu-write" : "cpu-read", Common::GetCurrentThreadName(),
                     VideoCore::Perf::current_pm4);
        }
    }
    (is_write ? Diag::C::readback_cpu_write : Diag::C::readback_cpu_read)
        .fetch_add(1, std::memory_order_relaxed);
    RbAdd(rb_cnt.calls);
    // nhlport stage 13a: the faulting guest thread copies and waits itself, so the GPU thread
    // keeps recording. Falls back to the GPU-thread path below for anything it can't do safely.
    if (rb_guest_mode != 0 && !assume_locks) {
        const u64 guest_start = rb_prof ? RbNowUs() : 0;
        RbResult result = ReadMemoryOnGuest(device_addr, size, is_write);
        if (result == RbResult::Open) {
            RbAdd(rb_cnt.guest_open);
            if (rb_guest_mode >= 2) {
                // Flush-only: the GPU thread just submits its open command buffer.
                liverpool->SendCommand<true>([this] {
                    Vulkan::SubmitInfo info{};
                    scheduler.Flush(info);
                });
                RbAdd(rb_cnt.flush_only);
                result = ReadMemoryOnGuest(device_addr, size, is_write);
                if (result == RbResult::Open) {
                    RbAdd(rb_cnt.open_again);
                }
            }
        }
        RbAdd(rb_cnt.guest_us, rb_prof ? RbNowUs() - guest_start : 0);
        if (result == RbResult::Done) {
            RbMaybeLog(rb_guest_mode);
            return;
        }
    }
    const u64 enqueue_us = rb_prof ? RbNowUs() : 0;
    const auto flush_request = [this, device_addr, size, is_write, enqueue_us] {
        const u64 run_start = rb_prof ? RbNowUs() : 0;
        RbAdd(rb_cnt.gpu_pickup_us, rb_prof ? run_start - enqueue_us : 0);
        RbAdd(rb_cnt.gpu_path);
        RbCensus(device_addr, false, 0);
        const u32 first_block = device_addr >> block_shift;
        const u32 last_block = (device_addr + size - 1) >> block_shift;
        const auto* arena = GetArena(first_block, last_block);

        // GPU-modified ranges come as many small scattered islands,
        // so the download is widened to a window around the request
        constexpr u64 WindowSize = 512_KB;
        const VAddr arena_end = arena->cpu_addr + arena->size_bytes;
        const VAddr window_start =
            std::max<VAddr>(Common::AlignDown(device_addr, WindowSize), arena->cpu_addr);
        const VAddr window_end = std::min<VAddr>(
            std::max<VAddr>(window_start + WindowSize, device_addr + size), arena_end);
        DownloadMemory(arena, window_start, window_end - window_start);
        if (is_write) {
            memory_tracker->MarkRegionAsCpuModified(device_addr, size);
        }
        RbAdd(rb_cnt.gpu_run_us, rb_prof ? RbNowUs() - run_start : 0);
    };
    if (assume_locks) {
        flush_request();
    } else {
        liverpool->SendCommand<true>(std::move(flush_request));
    }
    RbMaybeLog(rb_guest_mode);
}

// nhlport stage 13a: guest-thread readbacks. The faulting guest thread copies the data and
// waits for it itself, instead of handing the readback to the GPU thread.
bool BufferCache::RbWaitInFlight(std::unique_lock<std::mutex>& lk, VAddr start, VAddr end) {
    const auto overlaps = [&] {
        return std::ranges::any_of(rb_in_flight, [&](const RbInFlight& d) {
            return d.start < end && start < d.end;
        });
    };
    if (!overlaps()) {
        return false;
    }
    rb_cv.wait(lk, [&] { return !overlaps(); });
    return true;
}

BufferCache::RbContext* BufferCache::RbAcquire(u64 staging_size) {
    RbContext* context{};
    {
        std::scoped_lock lk{rb_ctx_mutex};
        if (!rb_free_contexts.empty()) {
            context = rb_free_contexts.back();
            rb_free_contexts.pop_back();
        } else {
            context = rb_contexts.emplace_back(std::make_unique<RbContext>()).get();
        }
    }
    const auto device = instance.GetDevice();
    if (!context->pool) {
        const vk::CommandPoolCreateInfo pool_ci = {
            .flags = vk::CommandPoolCreateFlagBits::eTransient |
                     vk::CommandPoolCreateFlagBits::eResetCommandBuffer,
            .queueFamilyIndex = instance.GetTransferQueueFamilyIndex(),
        };
        auto [pool_result, pool] = device.createCommandPoolUnique(pool_ci);
        ASSERT_MSG(pool_result == vk::Result::eSuccess, "Failed to create readback pool: {}",
                   vk::to_string(pool_result));
        context->pool = std::move(pool);
        const vk::CommandBufferAllocateInfo alloc_info = {
            .commandPool = *context->pool,
            .level = vk::CommandBufferLevel::ePrimary,
            .commandBufferCount = 1,
        };
        const auto alloc_result = device.allocateCommandBuffers(&alloc_info, &context->cmdbuf);
        ASSERT_MSG(alloc_result == vk::Result::eSuccess, "Failed to allocate readback cmdbuf");
        auto [fence_result, fence] = device.createFenceUnique(vk::FenceCreateInfo{});
        ASSERT_MSG(fence_result == vk::Result::eSuccess, "Failed to create readback fence: {}",
                   vk::to_string(fence_result));
        context->fence = std::move(fence);
    }
    if (!context->staging || context->staging->SizeBytes() < staging_size) {
        context->staging = std::make_unique<Buffer>(
            instance, 0, std::bit_ceil(std::max<u64>(staging_size, 256_KB)),
            MemoryType::HostCached, "nhlport readback staging");
    }
    return context;
}

void BufferCache::RbRelease(RbContext* context) {
    if (context->staging && context->staging->SizeBytes() > 4_MB) {
        context->staging.reset(); // keep only the usual sizes around
    }
    std::scoped_lock lk{rb_ctx_mutex};
    rb_free_contexts.push_back(context);
}

BufferCache::RbResult BufferCache::ReadMemoryOnGuest(VAddr device_addr, u64 size, bool is_write) {
    std::unique_lock lk{rb_mutex};
    const Buffer* arena{};
    VAddr window_start{};
    VAddr window_end{};
    do {
        // Only the GPU thread creates or migrates arenas (under rb_mutex); arenas are never freed.
        arena = address_space[device_addr >> ARENA_PAGE_BITS];
        if (!arena || arena != address_space[(device_addr + size - 1) >> ARENA_PAGE_BITS]) {
            RbAdd(rb_cnt.fb_arena);
            return RbResult::Fallback;
        }
        // Same window as the GPU-thread path.
        constexpr u64 WindowSize = 512_KB;
        const VAddr arena_end = arena->cpu_addr + arena->size_bytes;
        window_start = std::max<VAddr>(Common::AlignDown(device_addr, WindowSize), arena->cpu_addr);
        window_end = std::min<VAddr>(std::max<VAddr>(window_start + WindowSize, device_addr + size),
                                     arena_end);
    } while (RbWaitInFlight(lk, window_start, window_end));
    const u64 window_size = window_end - window_start;
    const VAddr arena_base = arena->cpu_addr;

    // Collect the GPU-written ranges without taking them yet: an open write sends us back.
    boost::container::small_vector<vk::BufferCopy, 8> copies;
    boost::container::small_vector<std::pair<VAddr, u64>, 8> taken;
    u64 total_size_bytes = 0;
    memory_tracker->ForEachDownloadRange<false>(window_start, window_size, [&](u64 address, u64 sz) {
        gpu_modified_ranges.ForEachInRange(address, sz, [&](VAddr start, VAddr end) {
            copies.push_back(vk::BufferCopy{
                .srcOffset = start - arena_base,
                .dstOffset = total_size_bytes,
                .size = end - start,
            });
            total_size_bytes += Common::AlignUp(end - start, u64{64});
        });
        taken.emplace_back(address, sz);
    });

    const auto finish_pages = [&] {
        // The faulting pages: no GPU data left in them -> clear their GPU bits (a page marked
        // CPU- and GPU-modified at once would be protected write-only), then the CPU write mark.
        const VAddr page_start = Common::AlignDown(device_addr, BYTES_PER_PAGE);
        const VAddr page_end = Common::AlignUp(device_addr + size, BYTES_PER_PAGE);
        if (gpu_modified_ranges.Intersects(page_start, page_end - page_start)) {
            // The GPU wrote these pages again meanwhile: leave them protected, the access faults
            // again and reads the new data back.
            return;
        }
        memory_tracker->UnmarkRegionAsGpuModified(page_start, page_end - page_start, false);
        if (is_write) {
            memory_tracker->MarkRegionAsCpuModified(device_addr, size);
        }
    };

    if (total_size_bytes == 0) {
        finish_pages();
        RbAdd(rb_cnt.guest_ok);
        RbAdd(rb_cnt.guest_empty);
        RbCensus(device_addr, true, 0);
        return RbResult::Done;
    }

    // The submission that wrote the data last (same bookkeeping as DownloadMemory).
    u64 max_tick = 0;
    for (const auto& copy : copies) {
        const VAddr start = arena_base + copy.srcOffset;
        const u64 first = start >> WRITE_TICK_WINDOW_BITS;
        const u64 last = (start + copy.size - 1) >> WRITE_TICK_WINDOW_BITS;
        for (u64 w = first; w <= last; ++w) {
            const auto it = gpu_write_ticks.find(w);
            if (it == gpu_write_ticks.end()) {
                RbAdd(rb_cnt.fb_unknown);
                return RbResult::Fallback;
            }
            max_tick = std::max(max_tick, it->second);
        }
    }
    if (max_tick >= scheduler.CurrentTick()) {
        return RbResult::Open; // still in the open command buffer
    }

    for (const auto& [address, sz] : taken) {
        gpu_modified_ranges.Subtract(address, sz);
    }
    const u64 download_id = ++rb_next_id;
    rb_in_flight.push_back({download_id, window_start, window_end});
    lk.unlock();

    RbContext* context = RbAcquire(total_size_bytes);
    const vk::CommandBuffer cmdbuf = context->cmdbuf;
    const auto reset_result = cmdbuf.reset();
    ASSERT(reset_result == vk::Result::eSuccess);
    const auto begin_result = cmdbuf.begin(vk::CommandBufferBeginInfo{
        .flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit,
    });
    ASSERT(begin_result == vk::Result::eSuccess);
    cmdbuf.copyBuffer(arena->Handle(), context->staging->Handle(),
                      std::span<const vk::BufferCopy>{copies.data(), copies.size()});
#pragma push_macro("MemoryBarrier")
#undef MemoryBarrier
    const vk::MemoryBarrier host_read = {
        .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
        .dstAccessMask = vk::AccessFlagBits::eHostRead,
    };
#pragma pop_macro("MemoryBarrier")
    cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eHost,
                           vk::DependencyFlags{}, host_read, {}, {});
    const auto end_result = cmdbuf.end();
    ASSERT(end_result == vk::Result::eSuccess);

    const vk::Semaphore wait_sem = scheduler.GetWorkSemaphore()->Handle();
    const vk::PipelineStageFlags wait_stage = vk::PipelineStageFlagBits::eTransfer;
    const vk::TimelineSemaphoreSubmitInfo timeline_si = {
        .waitSemaphoreValueCount = 1,
        .pWaitSemaphoreValues = &max_tick,
    };
    const vk::SubmitInfo submit_info = {
        .pNext = &timeline_si,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &wait_sem,
        .pWaitDstStageMask = &wait_stage,
        .commandBufferCount = 1,
        .pCommandBuffers = &cmdbuf,
    };
    {
        std::scoped_lock submit_lk{Vulkan::Scheduler::submit_mutex};
        const auto submit_result = instance.GetTransferQueue().submit(submit_info, *context->fence);
        ASSERT_MSG(submit_result == vk::Result::eSuccess, "Guest readback submit failed: {}",
                   vk::to_string(submit_result));
    }
    const u64 fence_start = rb_prof ? RbNowUs() : 0;
    const auto device = instance.GetDevice();
    for (u32 slices = 1;; ++slices) {
        // Never give up on a copy in flight; a wait this long means the GPU is stuck.
        const vk::Result wait_result = device.waitForFences(*context->fence, VK_TRUE, 2'000'000'000ULL);
        if (wait_result != vk::Result::eTimeout) {
            ASSERT_MSG(wait_result == vk::Result::eSuccess, "Guest readback wait failed: {}",
                       vk::to_string(wait_result));
            break;
        }
        LOG_WARNING(Render, "nhlport: guest readback of tick {} still waiting after {} s (window {:#x})",
                    max_tick, slices * 2, window_start);
    }
    const auto fence_reset = device.resetFences(*context->fence);
    ASSERT(fence_reset == vk::Result::eSuccess);
    RbAdd(rb_cnt.guest_fence_us, rb_prof ? RbNowUs() - fence_start : 0);

    context->staging->Invalidate(0, total_size_bytes);
    const u8* staging_data = context->staging->mapped_data.data();
    for (const auto& copy : copies) {
        memory->TryWriteBacking(std::bit_cast<u8*>(arena_base + copy.srcOffset),
                                staging_data + copy.dstOffset, copy.size);
    }
    RbRelease(context);

    lk.lock();
    // Clear the window's GPU bits except pages the GPU wrote again while the copy ran.
    boost::container::small_vector<std::pair<VAddr, VAddr>, 16> keep;
    gpu_modified_ranges.ForEachInRange(window_start, window_size, [&](VAddr start, VAddr end) {
        keep.emplace_back(Common::AlignDown(start, BYTES_PER_PAGE), Common::AlignUp(end, BYTES_PER_PAGE));
    });
    std::ranges::sort(keep);
    VAddr cursor = window_start;
    for (const auto& [keep_start, keep_end] : keep) {
        if (keep_start > cursor) {
            memory_tracker->UnmarkRegionAsGpuModified(cursor, keep_start - cursor, false);
        }
        cursor = std::max(cursor, keep_end);
    }
    if (cursor < window_end) {
        memory_tracker->UnmarkRegionAsGpuModified(cursor, window_end - cursor, false);
    }
    finish_pages();
    std::erase_if(rb_in_flight, [download_id](const RbInFlight& d) { return d.id == download_id; });
    lk.unlock();
    rb_cv.notify_all();
    RbAdd(rb_cnt.guest_ok);
    RbAdd(rb_cnt.guest_bytes, total_size_bytes);
    RbCensus(device_addr, true, total_size_bytes);
    return RbResult::Done;
}

bool BufferCache::InlineData(VAddr address, const void* data, u32 num_bytes) {
    if (address % 4 != 0 || num_bytes % 4 != 0 || num_bytes == 0 || num_bytes > 65536) {
        return false;
    }
    // Labels outside the guest mappings (e.g. emulator-side addresses above the GPU range) keep
    // the plain store; TryWriteBacking asserts on them.
    if (!memory->IsValidGpuMapping(address, num_bytes) || !memory->IsValidMapping(address, num_bytes)) {
        return false;
    }
    if (!memory->TryWriteBacking(std::bit_cast<void*>(address), data, num_bytes)) {
        return false;
    }
    if (IsRegionGpuModified(address, num_bytes)) {
        // The GPU copy is authoritative; patch it so shaders and later readbacks see the write.
        const auto [buffer, offset] = ObtainBuffer(address, num_bytes, true);
        runtime.InlineData(buffer, offset, data, num_bytes);
        return true;
    }
    // nhlport: a resident GPU copy gets the value as well instead of marking the page
    // CPU-modified. The next upload of a CPU-modified page copies the whole host page over
    // GPU-written ranges that share it, and unlike a guest write this path has no readback first:
    // NHL 24 keeps its fence labels next to the tile counters and indirect dispatch arguments of
    // the deferred lighting, which lost tile columns (black rectangles) in cutscenes whenever the
    // dynamic resolution changed between frames.
    const u64 first_block = address >> block_shift;
    const u64 last_block = (address + num_bytes - 1) >> block_shift;
    bool resident = true;
    resident_ranges.ForEachGap(first_block, last_block + 1, [&](u64, u64) { resident = false; });
    if (!resident) {
        memory_tracker->MarkRegionAsCpuModified(address, num_bytes);
        if (VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
            VideoCore::Perf::DrawLog(fmt::format(
                "inline f{} addr {:#x} size {} not-resident cpu-marked",
                VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed), address, num_bytes));
        }
        return true;
    }
    const auto* arena = GetArena(first_block, last_block);
    runtime.InlineData(arena, arena->Offset(address), data, num_bytes);
    if (VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
        VideoCore::Perf::DrawLog(fmt::format("inline f{} addr {:#x} size {} gpu-patched",
                                             VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed),
                                             address, num_bytes));
    }
    return true;
}

void BufferCache::NoteGpuWrite(VAddr device_addr, u64 size) {
    const u64 tick = scheduler.CurrentTick();
    const u64 first = device_addr >> WRITE_TICK_WINDOW_BITS;
    const u64 last = (device_addr + size - 1) >> WRITE_TICK_WINDOW_BITS;
    for (u64 w = first; w <= last; ++w) {
        gpu_write_ticks[w] = tick;
    }
}

void BufferCache::DownloadMemory(const Buffer* arena, VAddr device_addr, u64 size) {
    // nhlport stage 13a: held for the whole GPU-thread download; a guest download of the same
    // window finishes first (it never needs the GPU thread).
    auto rb_lk = RbLock();
    const RbHeldMark rb_mark{rb_lk.owns_lock()};
    if (rb_lk.owns_lock()) {
        RbWaitInFlight(rb_lk, device_addr, device_addr + size);
    }
    boost::container::small_vector<vk::BufferCopy, 1> copies;
    u64 total_size_bytes = 0;
    const VAddr arena_base = arena->cpu_addr;
    memory_tracker->ForEachDownloadRange<false>(device_addr, size, [&](u64 address, u64 size) {
        const auto add_download = [&](VAddr start, VAddr end) {
            const u64 new_offset = start - arena_base;
            const u64 new_size = end - start;
            copies.push_back(vk::BufferCopy{
                .srcOffset = new_offset,
                .dstOffset = total_size_bytes,
                .size = new_size,
            });
            // Align up to avoid cache conflicts
            constexpr u64 align = 64ULL;
            constexpr u64 mask = ~(align - 1ULL);
            total_size_bytes += (new_size + align - 1) & mask;
        };
        gpu_modified_ranges.ForEachInRange(address, size, add_download);
        gpu_modified_ranges.Subtract(address, size);
    });
    // nhlport: the submission that has to be complete before the copy may read the data.
    u64 max_tick = 0;
    bool ticks_known = true;
    for (const auto& copy : copies) {
        const VAddr start = arena_base + copy.srcOffset;
        const u64 first = start >> WRITE_TICK_WINDOW_BITS;
        const u64 last = (start + copy.size - 1) >> WRITE_TICK_WINDOW_BITS;
        for (u64 w = first; w <= last; ++w) {
            const auto it = gpu_write_ticks.find(w);
            if (it == gpu_write_ticks.end()) {
                ticks_known = false;
            } else {
                max_tick = std::max(max_tick, it->second);
            }
        }
    }
    if (ticks_known) {
        VideoCore::Perf::readback_tick_known.fetch_add(1, std::memory_order_relaxed);
        if (max_tick < scheduler.CurrentTick()) {
            VideoCore::Perf::readback_tick_old.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (total_size_bytes == 0) {
        return;
    }
    const auto download = staging_pool.Request(total_size_bytes, VideoCore::MemoryType::HostCached);
    for (auto& copy : copies) {
        copy.dstOffset += download.offset;
    }
    VideoCore::Perf::readback_calls.fetch_add(1, std::memory_order_relaxed);
    VideoCore::Perf::readback_bytes.fetch_add(total_size_bytes, std::memory_order_relaxed);
    if (VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
        std::string ranges;
        for (size_t i = 0; i < copies.size() && i < 8; ++i) {
            ranges += fmt::format(" [{:#x}+{:#x}]", arena_base + copies[i].srcOffset, copies[i].size);
        }
        VideoCore::Perf::DrawLog(fmt::format(
            "readback f{} window {:#x}+{:#x} ranges {} bytes {} max_tick {} known {} current {} thread {}:{}",
            VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed), device_addr, size,
            copies.size(), total_size_bytes, max_tick, ticks_known ? 1 : 0, scheduler.CurrentTick(),
            Common::GetCurrentThreadName(), ranges));
    }
    // nhlport: which GPU-written ranges a readback actually downloads (first 40, then every 500th)
    {
        static std::atomic<u64> count{0};
        const u64 n = count.fetch_add(1, std::memory_order_relaxed);
        if (n < 40 || n % 500 == 0) {
            std::string ranges;
            for (size_t i = 0; i < copies.size() && i < 6; ++i) {
                ranges += fmt::format(" [{:#x}+{:#x}]", arena_base + copies[i].srcOffset, copies[i].size);
            }
            LOG_INFO(Render, "readback ranges #{}: window {:#x}+{:#x} -> {} ranges, {} bytes:{}{}", n, device_addr,
                     size, copies.size(), total_size_bytes, ranges, copies.size() > 6 ? " ..." : "");
        }
    }
    if (transfer_readbacks) {
        // Writes still sitting in the open command buffer must be submitted first; their
        // submission signals CurrentTick(). Anything older is already in flight or done.
        if (!ticks_known || max_tick >= scheduler.CurrentTick()) {
            max_tick = scheduler.CurrentTick();
            Vulkan::SubmitInfo info{};
            scheduler.Flush(info);
        }
        const auto reset_result = transfer_cmdbuf.reset();
        ASSERT(reset_result == vk::Result::eSuccess);
        const vk::CommandBufferBeginInfo begin_info = {
            .flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit,
        };
        const auto begin_result = transfer_cmdbuf.begin(begin_info);
        ASSERT(begin_result == vk::Result::eSuccess);
        transfer_cmdbuf.copyBuffer(arena->Handle(), download.buffer->Handle(), copies);
        const auto end_result = transfer_cmdbuf.end();
        ASSERT(end_result == vk::Result::eSuccess);

        const u64 signal_value = transfer_semaphore.NextTick();
        const vk::Semaphore wait_sem = scheduler.GetWorkSemaphore()->Handle();
        const vk::Semaphore signal_sem = transfer_semaphore.Handle();
        const vk::PipelineStageFlags wait_stage = vk::PipelineStageFlagBits::eTransfer;
        const vk::TimelineSemaphoreSubmitInfo timeline_si = {
            .waitSemaphoreValueCount = 1,
            .pWaitSemaphoreValues = &max_tick,
            .signalSemaphoreValueCount = 1,
            .pSignalSemaphoreValues = &signal_value,
        };
        const vk::SubmitInfo submit_info = {
            .pNext = &timeline_si,
            .waitSemaphoreCount = 1,
            .pWaitSemaphores = &wait_sem,
            .pWaitDstStageMask = &wait_stage,
            .commandBufferCount = 1,
            .pCommandBuffers = &transfer_cmdbuf,
            .signalSemaphoreCount = 1,
            .pSignalSemaphores = &signal_sem,
        };
        {
            std::scoped_lock lk{Vulkan::Scheduler::submit_mutex};
            const auto submit_result = instance.GetTransferQueue().submit(submit_info);
            ASSERT_MSG(submit_result == vk::Result::eSuccess, "Readback submit failed: {}",
                       vk::to_string(submit_result));
        }
        VideoCore::Perf::gpu_waits.fetch_add(1, std::memory_order_relaxed);
        const auto wait_start = std::chrono::steady_clock::now();
        transfer_semaphore.Wait(signal_value);
        const auto waited_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                   std::chrono::steady_clock::now() - wait_start)
                                   .count();
        VideoCore::Perf::gpu_stall_ns.fetch_add(waited_ns, std::memory_order_relaxed);
        Diag::C::readback_wait_ns.fetch_add(static_cast<u64>(waited_ns), std::memory_order_relaxed);
        if (waited_ns > 1000000000LL) {
            LOG_WARNING(Render, "readback waited {} ms: graphics tick {} (current {}, known {}), "
                                "transfer value {} (known {}), {} ranges {} bytes, window {:#x}",
                        waited_ns / 1000000, max_tick, scheduler.CurrentTick(),
                        scheduler.GetWorkSemaphore()->KnownGpuTick(), signal_value,
                        transfer_semaphore.KnownGpuTick(), copies.size(), total_size_bytes,
                        device_addr);
        }
    } else {
        runtime.CopyBuffer(arena, download.buffer, copies);
        const auto finish_start = std::chrono::steady_clock::now();
        scheduler.Finish();
        Diag::C::readback_wait_ns.fetch_add(
            static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 std::chrono::steady_clock::now() - finish_start)
                                 .count()),
            std::memory_order_relaxed);
    }

    download.buffer->Invalidate(download.offset, download.size);
    for (const auto& copy : copies) {
        auto* dst_addr = std::bit_cast<u8*>(arena_base + copy.srcOffset);
        memory->TryWriteBacking(dst_addr, download.mapped + (copy.dstOffset - download.offset),
                                copy.size);
    }
    memory_tracker->UnmarkRegionAsGpuModified(device_addr, size, false);
}

std::pair<const Buffer*, u64> BufferCache::ObtainBuffer(VAddr device_addr, u32 size,
                                                        bool is_written, bool is_texel_buffer) {
    namespace P = VideoCore::Perf;
    // For read-only buffers use device local stream buffer to reduce renderpass breaks.
    bool stream_ok = !is_written && size <= STREAM_THRESHOLD;
    if (stream_ok) {
        const u64 t = P::BiT();
        stream_ok = !IsRegionGpuModified(device_addr, size);
        P::BiAdd(P::BiGpuMod, t);
    }
    if (stream_ok) {
        u64 t = P::BiT();
        const auto [data, offset] = stream_buffer.Map(size, instance.UniformMinAlignment());
        P::BiAdd(P::BiMap, t);
        t = P::BiT();
        memory->CopySparseMemory(device_addr, data, size);
        P::BiAdd(P::BiCopy, t);
        if (P::bufin_active || VideoCore::Census::active) {
            // nhlport stage 11a: would skipping repeat copies help? (hash cost is outside timers)
            // Hash a CPU-side copy: the stream buffer is write-combined GPU memory and reading it
            // back is extremely slow (~60 us per copy, first 11a build ran at 3 fps).
            static std::vector<u8> scratch;
            scratch.resize(size);
            memory->CopySparseMemory(device_addr, scratch.data(), size);
            const u64 h = XXH3_64bits(scratch.data(), size);
            const u64 frame = P::gpu_frame.load(std::memory_order_relaxed);
            const u64 key = device_addr ^ (u64(size) << 48);
            auto [it, fresh] = stream_last_hash.try_emplace(key, h, frame);
            const bool repeat = !fresh && it->second.first == h;
            if (P::bufin_active) {
                P::ProfAdd(P::bufin[P::BiStreamN], 1);
                if (repeat) {
                    P::ProfAdd(P::bufin[P::BiStreamRepeat], 1);
                    P::ProfAdd(P::bufin[P::BiStreamRepeatBytes], size);
                    if (it->second.second == frame) {
                        P::ProfAdd(P::bufin[P::BiStreamSameFrame], 1);
                    }
                }
            }
            if (VideoCore::Census::active && !repeat) { // nhlport stage 12a
                ++VideoCore::Census::d_stream_new;
            }
            if (!fresh) {
                it->second = {h, frame};
            }
            if (stream_last_hash.size() > (1u << 20)) {
                stream_last_hash.clear();
            }
        }
        t = P::BiT();
        stream_buffer.Commit();
        P::BiAdd(P::BiCommit, t);
        return {&stream_buffer, offset};
    }
    const u64 first_block = device_addr >> block_shift;
    const u64 last_block = (device_addr + size - 1) >> block_shift;
    u64 t = P::BiT();
    const auto* arena = GetArena(first_block, last_block);
    P::BiAdd(P::BiGet, t);
    t = P::BiT();
    EnsureResident(arena, first_block, last_block);
    P::BiAdd(P::BiResident, t);
    // nhlport stage 13a: a guest readback must not see the tracker's GPU bits set by this sync
    // before the range is in gpu_modified_ranges, so both happen under rb_mutex.
    std::unique_lock<std::mutex> rb_lk;
    if (is_written) {
        rb_lk = RbLock();
    }
    const RbHeldMark rb_mark{rb_lk.owns_lock()};
    t = P::BiT();
    SynchronizeMemory(arena, device_addr, size, is_written, is_texel_buffer);
    P::BiAdd(P::BiSync, t);
    if (P::bufin_active) {
        P::ProfAdd(P::bufin[P::BiSyncCalls], 1);
    }
    if (is_written) {
        t = P::BiT();
        gpu_modified_ranges.Add(device_addr, size);
        NoteGpuWrite(device_addr, size);
        P::BiAdd(P::BiWrite, t);
        if (P::bufin_active) {
            P::ProfAdd(P::bufin[P::BiWritten], 1);
        }
    }
    return {arena, arena->Offset(device_addr)};
}

std::pair<const Buffer*, u64> BufferCache::ObtainBufferForImage(VAddr device_addr, u32 size) {
    if (IsRegionGpuModified(device_addr, size)) {
        return ObtainBuffer(device_addr, size, false);
    }
    const u64 prof_start = UploadProf::on ? UploadProf::NowNs() : 0; // nhlport stage 16a
    const auto staging = staging_pool.Request(size, VideoCore::MemoryType::HostUncached,
                                              instance.StorageMinAlignment());
    const u64 prof_alloc = UploadProf::on ? UploadProf::NowNs() : 0;
    memory->CopySparseMemory(device_addr, staging.mapped, staging.size);
    staging.Flush();
    if (UploadProf::on) {
        UploadProf::alloc_ns = prof_alloc - prof_start;
        UploadProf::copy_ns = UploadProf::NowNs() - prof_alloc;
    }
    return {staging.buffer, staging.offset};
}

bool BufferCache::IsRegionCpuModified(VAddr addr, size_t size) {
    return memory_tracker->IsRegionCpuModified(addr, size);
}

bool BufferCache::IsRegionGpuModified(VAddr addr, size_t size) {
    return memory_tracker->IsRegionGpuModified(addr, size);
}

void BufferCache::SynchronizeDmaBuffers() {
    fault_process_pending = true;
    for (const auto& range : resident_ranges) {
        const u64 page = range.start >> (ARENA_PAGE_BITS - block_shift);
        const VAddr device_addr = range.start << block_shift;
        const u64 size = (range.end - range.start) << block_shift;
        SynchronizeMemory(address_space[page], device_addr, size, false, false);
    }
}

const Buffer* BufferCache::GetArena(u64 first_block, u64 last_block) {
    const u64 first_page = first_block >> blocks_per_arena_page_shift;
    const u64 last_page = last_block >> blocks_per_arena_page_shift;
    ASSERT_MSG(last_page - first_page <= 1,
               "Buffer request cannot span more than two VA arena pages");

    const auto* first_arena = address_space[first_page];
    const auto* last_arena = address_space[last_page];
    if (first_arena == last_arena) {
        if (!first_arena) {
            const auto rb_lk = RbLock(); // nhlport stage 13a: guests read address_space
            const RbHeldMark rb_mark{rb_lk.owns_lock()};
            const u64 base_block = Common::AlignDownPow2<u64>(first_block, blocks_per_arena_page);
            const u64 num_pages = last_page - first_page + 1;
            const auto* new_arena =
                &arenas.emplace_back(instance, base_block << block_shift,
                                     num_pages << ARENA_PAGE_BITS, MemoryType::Sparse);
            address_space[first_page] = new_arena;
            address_space[last_page] = new_arena;
        }
        return address_space[first_page];
    }

    LOG_WARNING(Render, "Migrating arena");
    const auto rb_lk = RbLock(); // nhlport stage 13a: guests read address_space
    const RbHeldMark rb_mark{rb_lk.owns_lock()};

    const u64 first_addr = first_arena ? first_arena->cpu_addr : (first_page << ARENA_PAGE_BITS);
    const u64 first_size = first_arena ? first_arena->size_bytes : ARENA_PAGE_SIZE;
    const u64 last_size = last_arena ? last_arena->size_bytes : ARENA_PAGE_SIZE;

    const u64 base_block = first_addr >> block_shift;
    const u64 total_size = first_size + last_size;
    const u64 end_block = (first_addr + total_size) >> block_shift;
    auto* new_arena = &arenas.emplace_back(instance, first_addr, total_size, MemoryType::Sparse);
    auto* bind = BindsForArena(new_arena);
    resident_ranges.ForEachInRange(base_block, end_block, [&](const Backing& backing) {
        const u64 start = std::max(base_block, backing.start);
        const u64 end = std::min(end_block, backing.end);
        bind->binds.push_back(vk::SparseMemoryBind{
            .resourceOffset = (start - base_block) << block_shift,
            .size = (end - start) << block_shift,
            .memory = backing.memory,
            .memoryOffset = (backing.offset + start - backing.start) << block_shift,
        });
    });

    u64 base_page = first_addr >> ARENA_PAGE_BITS;
    for (u32 page = 0; page < (first_size >> ARENA_PAGE_BITS); ++page) {
        address_space[base_page + page] = new_arena;
    }
    base_page = last_page;
    for (u32 page = 0; page < (last_size >> ARENA_PAGE_BITS); ++page) {
        address_space[base_page + page] = new_arena;
    }
    return new_arena;
}

void BufferCache::EnsureResident(const Buffer* arena, u64 first_block, u64 last_block) {
    u32 resident_blocks{};
    IntervalList bind_ranges;
    resident_ranges.ForEachGap(first_block, last_block + 1, [&](u64 start, u64 end) {
        resident_blocks += end - start;
        bind_ranges.Add({start, end});
    });

    if (bind_ranges.Empty()) {
        return;
    }

    const vk::MemoryAllocateFlagsInfo alloc_flags = {
        .flags = vk::MemoryAllocateFlagBits::eDeviceAddress,
    };
    const vk::MemoryAllocateInfo alloc_info = {
        .pNext = &alloc_flags,
        .allocationSize = resident_blocks << block_shift,
        .memoryTypeIndex = arena_memory_type_index,
    };
    // nhlport: NHL 24 fills VRAM; instead of crashing on ErrorOutOfDeviceMemory, retry this
    // allocation in system memory (slower for the GPU, but the game keeps running).
    u64 pool_base = 0;
    const bool from_pool = arena_pool && arena_pool_used + alloc_info.allocationSize <= arena_pool_size;
    vk::ResultValue<vk::DeviceMemory> alloc_result{vk::Result::eSuccess, arena_pool};
    if (from_pool) {
        pool_base = arena_pool_used;
        arena_pool_used += alloc_info.allocationSize;
        // nhlport: log pool growth (every 32 MB) to see how fast arena backing is consumed.
        static const bool diag = [] {
            const char* e = std::getenv("NHLPORT_DIAG");
            return e && e[0] == '1';
        }();
        if (diag && (arena_pool_used >> 25) != (pool_base >> 25)) {
            if (FILE* f = std::fopen("nhl24_vkfail.txt", "a")) {
                std::fprintf(f, "arena pool: %llu MB used of %llu MB (t=%lld s)\n",
                             static_cast<unsigned long long>(arena_pool_used >> 20),
                             static_cast<unsigned long long>(arena_pool_size >> 20),
                             static_cast<long long>(std::time(nullptr)));
                std::fclose(f);
            }
        }
    } else {
        alloc_result = instance.GetDevice().allocateMemory(alloc_info);
    }
    if (alloc_result.result == vk::Result::eErrorOutOfDeviceMemory &&
        arena_fallback_memory_type_index) {
        LOG_WARNING(Render, "nhlport: VRAM full, allocating {} KB arena backing in system memory",
                    alloc_info.allocationSize >> 10);
        vk::MemoryAllocateInfo fallback_info = alloc_info;
        fallback_info.memoryTypeIndex = *arena_fallback_memory_type_index;
        alloc_result = instance.GetDevice().allocateMemory(fallback_info);
    }
    if (alloc_result.result != vk::Result::eSuccess) {
        if (FILE* f = std::fopen("nhl24_vkfail.txt", "a")) {
            std::fprintf(f, "pool used %llu of %llu KB\n", static_cast<unsigned long long>(arena_pool_used >> 10), static_cast<unsigned long long>(arena_pool_size >> 10));
            std::fprintf(f, "EnsureResident: alloc %llu KB failed (%s), type_idx %u, fallback %d, bits 0x%x\n",
                         static_cast<unsigned long long>(alloc_info.allocationSize >> 10),
                         vk::to_string(alloc_result.result).c_str(), arena_memory_type_index,
                         arena_fallback_memory_type_index ? static_cast<int>(*arena_fallback_memory_type_index) : -1,
                         arena_memory_type_bits);
            std::fclose(f);
        }
    }
    const auto device_memory = Vulkan::Check(std::move(alloc_result));

    boost::container::small_vector<vk::BufferCopy, 8> copies;
    const auto staging =
        staging_pool.Request(resident_blocks * sizeof(vk::DeviceAddress), MemoryType::HostUncached);

    u64 memory_offset{};
    ArenaBinds* binds = BindsForArena(arena);
    auto* bda_addrs = reinterpret_cast<vk::DeviceAddress*>(staging.mapped);
    u64 offset = staging.offset;
    for (const auto& range : bind_ranges) {
        Backing backing;
        backing.start = range.start;
        backing.end = range.end;
        backing.memory = device_memory;
        backing.offset = (pool_base + memory_offset) >> block_shift;
        resident_ranges.Add(backing);

        LOG_DEBUG(Render, "Making range start={}, end={} resident", backing.start, backing.end);

        const auto& bind = binds->binds.emplace_back(vk::SparseMemoryBind{
            .resourceOffset = (range.start << block_shift) - arena->cpu_addr,
            .size = (range.end - range.start) << block_shift,
            .memory = device_memory,
            .memoryOffset = pool_base + memory_offset,
        });
        memory_offset += bind.size;

        for (u32 block = 0; block < bind.size; block += block_size) {
            *(bda_addrs++) = arena->BufferDeviceAddress() + bind.resourceOffset + block;
        }
        const u64 copy_size = (backing.end - backing.start) * sizeof(vk::DeviceAddress);
        copies.emplace_back(offset, backing.start * sizeof(vk::DeviceAddress), copy_size);
        offset += copy_size;
    }

    staging.Flush();
    runtime.CopyBuffer(staging.buffer, bda_pagetable_buffer.get(), copies);
}

bool BufferCache::SynchronizeMemory(const Buffer* arena, VAddr device_addr, u32 size,
                                    bool is_written, bool is_texel_buffer) {
    boost::container::small_vector<vk::BufferCopy, 4> copies;
    size_t total_size_bytes{};
    namespace P = VideoCore::Perf; // nhlport stage 11c
    u64 t_walk = P::BiT();
    P::sync_walk_active = P::bufin_active;
    P::rp_walk_active = P::buf_prof_on; // nhlport stage 11d-0
    P::rp_acc_extra = 0;
    memory_tracker->ForEachUploadRange(device_addr, size, is_written, [&](u64 addr, u64 size) {
        copies.emplace_back(total_size_bytes, addr, size);
        total_size_bytes += size;
        if (VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
            // nhlport trace: a host page copied over ranges the GPU wrote ("clobber")
            gpu_modified_ranges.ForEachInRange(addr, size, [&](VAddr start, VAddr end) {
                VideoCore::Perf::DrawLog(fmt::format(
                    "clobber f{} req {:#x}+{:#x} {} upload {:#x}+{:#x} over gpu {:#x}+{:#x} thread {}",
                    VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed), device_addr, size,
                    is_written ? "w" : "r", addr, size, start, end - start,
                    Common::GetCurrentThreadName()));
            });
        }
    });
    P::sync_walk_active = false;
    P::BiAdd(P::BiSyncWalk, t_walk);
    if (VideoCore::Census::active && !copies.empty()) { // nhlport stage 12a
        ++VideoCore::Census::d_uploads;
    }
    if (P::rp_walk_active) { // nhlport stage 11d-0
        P::rp_walk_active = false;
        P::ProfAdd(P::bufin[P::BiRpWalks], 1);
        if (!copies.empty()) {
            P::ProfAdd(P::bufin[P::BiRpUploads], 1);
        }
        if (P::rp_acc_extra != 0) {
            P::ProfAdd(P::bufin[P::BiRpReWalks], 1);
            P::ProfAdd(P::bufin[P::BiRpRePages], P::rp_acc_extra);
            if (copies.empty()) {
                P::ProfAdd(P::bufin[P::BiRpExtraUploads], 1);
            }
        }
    }
    if (VideoCore::Perf::bufin_active && !copies.empty()) {
        VideoCore::Perf::ProfAdd(VideoCore::Perf::bufin[VideoCore::Perf::BiSyncUploads], 1);
        VideoCore::Perf::ProfAdd(VideoCore::Perf::bufin[VideoCore::Perf::BiSyncBytes],
                                 total_size_bytes);
    }
    if (!copies.empty()) {
        u64 t_up = P::BiT();
        const auto staging = staging_pool.Request(total_size_bytes, MemoryType::HostUncached);
        P::BiAdd(P::BiSyncUpSubmit, t_up);
        t_up = P::BiT();
        for (auto& copy : copies) {
            memory->CopySparseMemory(copy.dstOffset, staging.mapped + copy.srcOffset, copy.size);
            copy.srcOffset += staging.offset;
            copy.dstOffset -= arena->cpu_addr;
        }
        P::BiAdd(P::BiSyncUpCopy, t_up);
        t_up = P::BiT();
        staging.Flush();
        runtime.CopyBuffer(staging.buffer, arena, copies);
        P::BiAdd(P::BiSyncUpSubmit, t_up);
    }
    if (is_texel_buffer && !is_written) {
        if (VideoCore::Perf::bufin_active) {
            VideoCore::Perf::ProfAdd(VideoCore::Perf::bufin[VideoCore::Perf::BiSyncImage], 1);
        }
        return SyncTexelFromImage(arena, device_addr, size);
    }
    return false;
}

bool BufferCache::SyncTexelFromImage(const Buffer* arena, VAddr device_addr, u32 size) {
    namespace P = VideoCore::Perf;
    const u64 t = P::BiT();
    const int mode = P::sync_memo_mode;
    SyncMemoEntry* slot = nullptr;
    bool memo_hit = false;
    if (mode != 0) {
        slot = &sync_memo[SyncMemoIndex(device_addr)];
        memo_hit = slot->gen != 0 && slot->addr == device_addr &&
                   slot->gen == texture_cache.SyncGeneration();
        if (memo_hit) {
            if (P::bufin_active) {
                P::ProfAdd(P::bufin[P::BiImgMemoHit], 1);
            }
            if (mode == 1) {
                P::BiAdd(P::BiSyncImg, t);
                return false;
            }
        }
    }
    const bool result = SynchronizeMemoryFromImage(arena, device_addr, size);
    if (P::bufin_active) {
        static constexpr P::BufIn kOutcome[] = {P::BiImgNone, P::BiImgMeta, P::BiImgFiltered,
                                                P::BiImgOutside, P::BiImgCopy};
        P::ProfAdd(P::bufin[kOutcome[static_cast<u32>(sync_outcome)]], 1);
    }
    if (slot) {
        if (memo_hit && sync_outcome != SyncOutcome::None) {
            // verify mode: the memo would have skipped real work
            slot->gen = 0;
            if (P::bufin_active) {
                P::ProfAdd(P::bufin[P::BiImgMemoDiff], 1);
            }
            if (P::sync_memo_diffs.fetch_add(1, std::memory_order_relaxed) < 8) {
                LOG_WARNING(Render_Vulkan, "nhlport sync memo diff @ {:#x} size {:#x} outcome {}",
                            device_addr, size, static_cast<u32>(sync_outcome));
            }
        } else if (!memo_hit && sync_outcome == SyncOutcome::None) {
            slot->addr = device_addr;
            slot->gen = texture_cache.SyncGeneration();
        }
    }
    P::BiAdd(P::BiSyncImg, t);
    return result;
}

bool BufferCache::IsRealCmaskRead(VAddr device_addr, u32 size) {
    // Metadata is only known by address, and NHL 24 reuses that memory while the old render target
    // is still cached. Writing "fully expanded" over whatever lives there now hands the shader
    // garbage counts, which kept the GPU busy for many seconds ("Device lost" on slower or
    // stricter systems). The shader that really reads the CMASK binds all of it.
    static const bool strict = [] {
        const char* env = std::getenv("NHLPORT_META_STRICT");
        return !env || env[0] != '0';
    }();
    const u32 meta_size = texture_cache.MetaSize(device_addr);
    const bool real = meta_size == 0 || size == meta_size;
    if (!real || !texture_cache.IsMetaShaderRead(device_addr)) {
        static std::atomic<u64> num_reads{0};
        const u64 n = num_reads.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 200 || n % 1000 == 0) {
            LOG_INFO(Render_Vulkan,
                     "nhlport: CMASK read #{} {} @ {:#x} cs {:#x}: binds {} bytes, CMASK has {} ({})",
                     n, real ? "real" : "STALE, data left alone", device_addr, reader_hash, size,
                     meta_size, texture_cache.DescribeMeta(device_addr));
        }
    }
    return real || !strict;
}

bool BufferCache::IsRealHtileRead(VAddr device_addr, u32 size) {
    const u32 min_size = texture_cache.MetaSize(device_addr);
    const bool real = min_size == 0 || (size >= min_size && size <= u64(min_size) * 16 + 64_KB);
    static std::atomic<u64> num_reads{0};
    const u64 n = num_reads.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 20 || (!real && n <= 2000) || n % 100000 == 0) {
        LOG_INFO(Render_Vulkan,
                 "nhlport: HTILE read #{} {} @ {:#x} cs {:#x}: binds {} bytes, at least {} ({})", n,
                 real ? "real" : "STALE, data left alone", device_addr, reader_hash, size, min_size,
                 texture_cache.DescribeMeta(device_addr));
    }
    return real;
}

bool BufferCache::SynchronizeMemoryFromImage(const Buffer* arena, VAddr device_addr, u32 size) {
    sync_outcome = SyncOutcome::Outside; // nhlport stage 11b (refined below)
    bool meta_seen = false;
    auto type = texture_cache.IsMeta(device_addr);
    if ((type == TextureCache::MetaType::CMask && !IsRealCmaskRead(device_addr, size)) ||
        (type == TextureCache::MetaType::HTile && !IsRealHtileRead(device_addr, size))) {
        texture_cache.DropMeta(device_addr);
        type.reset();
    }
    if (type) {
        meta_seen = true;
        sync_outcome = SyncOutcome::Meta;
        if (*type == TextureCache::MetaType::HTile) {
            static constexpr u32 ZmaskUncompressed = 0xf;
            runtime.FillBuffer(arena, arena->Offset(device_addr), size, ZmaskUncompressed);
            return true;
        } else if (*type == TextureCache::MetaType::CMask) {
            // nhlport: NHL 24 (Frostbite) reads colour-buffer CMASK surfaces from compute
            // shaders. The emulator applies fast clears to the image itself, so the metadata it
            // hands out mirrors the tracked state: while the surface is fast-cleared every 4-bit
            // tile entry reads 0x0 ("cleared"), otherwise 0xF ("fully expanded"), the counterpart
            // of the HTile case above.
            const bool cleared = texture_cache.IsMetaCleared(device_addr, 0);
            const u32 cmask_fill = cleared ? 0u : 0xffffffffu;
            runtime.FillBuffer(arena, arena->Offset(device_addr), size, cmask_fill);
            // The game then treats every 4x4 block of the target as drawn (NHL 24 UI coverage
            // mask); remembered for the diagnostic log.
            if (!texture_cache.IsMetaShaderRead(device_addr)) {
                texture_cache.MarkMetaShaderRead(device_addr);
                LOG_INFO(Render_Vulkan, "CMASK {:#x} ({}) is read by a shader", device_addr,
                         texture_cache.DescribeMeta(device_addr));
            }
            return true;
        } else {
            LOG_WARNING(Render_Vulkan, "Unhandled metadata type {}", magic_enum::enum_name(*type));
        }
        sync_outcome = SyncOutcome::Outside;
    }
    const ImageId image_id = texture_cache.FindImageFromRange(device_addr, size);
    if (!image_id) {
        sync_outcome = (meta_seen || texture_cache.HasImageKey(device_addr)) ? SyncOutcome::Filtered
                                                                             : SyncOutcome::None;
        return false;
    }
    Image& image = texture_cache.GetImage(image_id);
    const VAddr image_addr = image.info.guest_address;
    const VAddr image_end = image_addr + image.info.guest_size;
    // The image lookup works in 256-byte buckets, so a neighbouring texel buffer can hit an
    // image it does not touch. A view starting inside the image tiles the whole image in place.
    if (device_addr < image_addr || device_addr >= image_end) {
        return false;
    }
    if (device_addr != image_addr) {
        if (!arena->IsInBounds(image_addr, image.info.guest_size)) {
            return false;
        }
        EnsureResident(arena, image_addr >> block_shift, (image_end - 1) >> block_shift);
    }
    const u64 arena_offset = arena->Offset(image_addr);
    boost::container::small_vector<vk::BufferImageCopy, 8> buffer_copies;
    for (u32 mip = 0; mip < image.info.resources.levels; mip++) {
        const auto& mip_info = image.info.mips_layout[mip];
        const u32 width = std::max(image.info.size.width >> mip, 1u);
        const u32 height = std::max(image.info.size.height >> mip, 1u);
        const u32 depth = std::max(image.info.size.depth >> mip, 1u);
        if (arena_offset + mip_info.offset + mip_info.size > arena->size_bytes) {
            break;
        }
        buffer_copies.push_back(vk::BufferImageCopy{
            .bufferOffset = mip_info.offset,
            .bufferRowLength = mip_info.pitch,
            .bufferImageHeight = mip_info.height,
            .imageSubresource{
                .aspectMask = image.aspect_mask & ~vk::ImageAspectFlagBits::eStencil,
                .mipLevel = mip,
                .baseArrayLayer = 0,
                .layerCount = image.info.resources.layers,
            },
            .imageOffset = {0, 0, 0},
            .imageExtent = {width, height, depth},
        });
    }
    if (buffer_copies.empty()) {
        return false;
    }
    auto& tile_manager = texture_cache.GetTileManager();
    tile_manager.TileImage(image, buffer_copies, arena, arena_offset);
    sync_outcome = SyncOutcome::Copy;
    return true;
}

void BufferCache::SubmitPendingArenaBinds(Vulkan::SubmitInfo& info) {
    if (pending_binds.empty()) {
        return;
    }

    std::vector<vk::SparseBufferMemoryBindInfo> buffer_binds;
    buffer_binds.reserve(pending_binds.size());

    for (const auto& binds : pending_binds) {
        buffer_binds.emplace_back(vk::SparseBufferMemoryBindInfo{
            .buffer = binds.arena->Handle(),
            .bindCount = static_cast<u32>(binds.binds.size()),
            .pBinds = binds.binds.data(),
        });
    }

    const u64 signal_tick = memory_semaphore.NextTick();
    const auto signal_sema = memory_semaphore.Handle();

    const vk::TimelineSemaphoreSubmitInfo timeline_si = {
        .signalSemaphoreValueCount = 1u,
        .pSignalSemaphoreValues = &signal_tick,
    };

    const vk::BindSparseInfo sparse_info = {
        .pNext = &timeline_si,
        .bufferBindCount = static_cast<u32>(buffer_binds.size()),
        .pBufferBinds = buffer_binds.data(),
        .signalSemaphoreCount = 1u,
        .pSignalSemaphores = &signal_sema,
    };

    info.AddWait(signal_sema, signal_tick);
    auto submit_result = instance.GetGraphicsQueue().bindSparse(sparse_info);
    ASSERT_MSG(submit_result != vk::Result::eErrorDeviceLost, "Device lost during submit");

    pending_binds.clear();
}

} // namespace VideoCore
