// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>
#include <deque>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <vector>
#include <boost/container/small_vector.hpp>

#include "common/interval_set.h"
#include "common/types.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/buffer_cache/fault_manager.h"
#include <absl/container/flat_hash_map.h>
#include "video_core/buffer_cache/range_set.h"
#include "video_core/renderer_vulkan/vk_semaphore.h"

namespace AmdGpu {
struct Liverpool;
}

namespace Core {
class MemoryManager;
}

namespace Vulkan {
class GraphicsPipeline;
struct SubmitInfo;
class Runtime;
class StagingBufferPool;
} // namespace Vulkan

namespace VideoCore {

class TextureCache;
class MemoryTracker;
class PageManager;

class BufferCache {
    static constexpr u64 ADDRESS_SPACE_BITS = 40;
    static constexpr u64 ARENA_PAGE_BITS = 32;
    static constexpr u64 ARENA_PAGE_SIZE = u64{1} << ARENA_PAGE_BITS;
    static constexpr u64 NUM_ARENA_PAGES = u64{1} << (ADDRESS_SPACE_BITS - ARENA_PAGE_BITS);
    static constexpr u64 MIN_BLOCK_SIZE = 16_KB;
    static constexpr u64 STREAM_THRESHOLD = 16_KB;

public:
    explicit BufferCache(const Vulkan::Instance& instance, Vulkan::Scheduler& scheduler,
                         Vulkan::Runtime& runtime, AmdGpu::Liverpool* liverpool,
                         TextureCache& texture_cache, PageManager& tracker);
    ~BufferCache();

    /// Returns a pointer to GDS device local buffer.
    [[nodiscard]] const Buffer* GetGdsBuffer() const noexcept {
        return &gds_buffer;
    }

    /// Retrieves the device local DBA page table buffer.
    [[nodiscard]] Buffer* GetBdaPageTableBuffer() noexcept {
        return bda_pagetable_buffer.get();
    }

    /// Retrieves the fault buffer.
    [[nodiscard]] Buffer* GetFaultBuffer() noexcept {
        return fault_manager->GetFaultBuffer();
    }

    /// Retrieves the stream buffer.
    [[nodiscard]] StreamBuffer& GetStreamBuffer() noexcept {
        return stream_buffer;
    }

    /// Returns minimum granularity of a sparse memory bind.
    u32 GetSparsePageShift() const noexcept {
        return block_shift;
    }

    void TickFrame();

    /// Invalidates any buffer in the logical page range.
    void InvalidateMemory(VAddr device_addr, u64 size, bool assume_locks = false);

    /// Flushes any GPU modified buffer in the logical page range back to CPU memory.
    void ReadMemory(VAddr device_addr, u64 size, bool is_write = false, bool assume_locks = false);

    /// nhlport: write guest memory from the GPU thread without touching page protection;
    /// patches the GPU copy when the range is GPU-modified. Returns false if not backed.
    bool InlineData(VAddr address, const void* data, u32 num_bytes);

    /// Finds a buffer for the specified region.
    [[nodiscard]] std::pair<const Buffer*, u64> ObtainBuffer(VAddr device_addr, u32 size,
                                                             bool is_written,
                                                             bool is_texel_buffer = false);

    /// Attempts to obtain a buffer without modifying the cache contents.
    [[nodiscard]] std::pair<const Buffer*, u64> ObtainBufferForImage(VAddr device_addr, u32 size);

    /// Return true when a region is modified from the CPU
    [[nodiscard]] bool IsRegionCpuModified(VAddr addr, size_t size);

    /// Return true when a region is modified from the GPU
    [[nodiscard]] bool IsRegionGpuModified(VAddr addr, size_t size);

    /// Synchronizes all buffers needed for DMA.
    void SynchronizeDmaBuffers();

    /// Commits pending sparse buffer memory binds. Must be called before every scheduler submit.
    void SubmitPendingArenaBinds(Vulkan::SubmitInfo& info);

private:
    struct ArenaBinds {
        const Buffer* arena;
        boost::container::small_vector<vk::SparseMemoryBind, 32> binds;
    };

    ArenaBinds* BindsForArena(const Buffer* arena) {
        auto it = std::ranges::find(pending_binds, arena, &ArenaBinds::arena);
        if (it != pending_binds.end()) {
            return std::addressof(*it);
        }
        return &pending_binds.emplace_back(arena);
    }

    const Buffer* GetArena(u64 first_block, u64 last_block);

    void EnsureResident(const Buffer* arena, u64 first_block, u64 last_block);

    void DownloadMemory(const Buffer* arena, VAddr device_addr, u64 size);

    bool SynchronizeMemory(const Buffer* arena, VAddr device_addr, u32 size, bool is_written,
                           bool is_texel_buffer);

    bool SynchronizeMemoryFromImage(const Buffer* arena, VAddr device_addr, u32 size);

    /// nhlport stage 11b: texel-buffer image sync with the "nothing to do" memo + outcome counts.
    bool SyncTexelFromImage(const Buffer* arena, VAddr device_addr, u32 size);

    /// nhlport: whether a texel-buffer read at a CMASK address really reads that CMASK.
    bool IsRealCmaskRead(VAddr device_addr, u32 size);
    /// nhlport: the same for HTILE. Its padding isn't tracked, so only clear mismatches count.
    bool IsRealHtileRead(VAddr device_addr, u32 size);

    enum class SyncOutcome : u8 { None, Meta, Filtered, Outside, Copy };
    struct SyncMemoEntry {
        VAddr addr{};
        u64 gen{}; ///< TextureCache::SyncGeneration() when stored; 0 = empty
    };
    static constexpr size_t SyncMemoSize = 1024;
    static size_t SyncMemoIndex(VAddr addr) noexcept {
        return size_t((addr * 0x9E3779B97F4A7C15ull) >> 54) & (SyncMemoSize - 1);
    }
    std::array<SyncMemoEntry, SyncMemoSize> sync_memo{}; ///< GPU thread only
    SyncOutcome sync_outcome{SyncOutcome::None};         ///< set by SynchronizeMemoryFromImage

public:
    u64 reader_hash{}; ///< nhlport: shader whose buffers are being bound (log lines only)

private:

    const Vulkan::Instance& instance;
    Vulkan::Scheduler& scheduler;
    Vulkan::Runtime& runtime;
    Vulkan::StagingBufferPool& staging_pool;
    AmdGpu::Liverpool* liverpool;
    Core::MemoryManager* memory;
    TextureCache& texture_cache;
    std::unique_ptr<MemoryTracker> memory_tracker;

    StreamBuffer stream_buffer;
    Buffer gds_buffer;
    RangeSet gpu_modified_ranges;
    /// nhlport: scheduler tick of the newest GPU write per 512 KB window (the readback window
    /// size), so a readback waits for exactly that submission on the transfer queue.
    static constexpr u64 WRITE_TICK_WINDOW_BITS = 19;
    absl::flat_hash_map<u64, u64> gpu_write_ticks;
    /// nhlport stage 11a: last stream copy per (address, size): content hash + GPU frame.
    absl::flat_hash_map<u64, std::pair<u64, u64>> stream_last_hash;
    void NoteGpuWrite(VAddr device_addr, u64 size);
    Vulkan::Semaphore transfer_semaphore;
    vk::UniqueCommandPool transfer_pool;
    vk::CommandBuffer transfer_cmdbuf;
    bool transfer_readbacks{};

    // nhlport stage 13a: readbacks on the faulting guest thread (NHLPORT_RB_GUEST=1, =2 adds
    // flush-only for writes still in the open command buffer). With the switch off nothing below
    // is used and no lock is taken.
    enum class RbResult { Done, Open, Fallback };
    struct RbInFlight {
        u64 id;
        VAddr start;
        VAddr end;
    };
    struct RbContext {
        vk::UniqueCommandPool pool;
        vk::CommandBuffer cmdbuf;
        vk::UniqueFence fence;
        std::unique_ptr<Buffer> staging;
    };
    RbResult ReadMemoryOnGuest(VAddr device_addr, u64 size, bool is_write);
    /// Waits (releasing lk) until no guest download overlaps [start, end). True if it waited.
    bool RbWaitInFlight(std::unique_lock<std::mutex>& lk, VAddr start, VAddr end);
    RbContext* RbAcquire(u64 staging_size);
    void RbRelease(RbContext* context);
    /// Takes rb_mutex when the guest path is on and this thread doesn't hold it yet (a GPU-thread
    /// fault inside a locked section re-enters through ReadMemory), else does nothing.
    std::unique_lock<std::mutex> RbLock() {
        if (rb_guest_mode == 0 || rb_held) {
            return {};
        }
        return std::unique_lock<std::mutex>{rb_mutex};
    }
    /// Marks rb_mutex as held by this thread; declare it right after the lock it belongs to.
    struct RbHeldMark {
        bool on;
        explicit RbHeldMark(bool owns) : on{owns} {
            if (on) {
                rb_held = true;
            }
        }
        ~RbHeldMark() {
            if (on) {
                rb_held = false;
            }
        }
    };
    static inline thread_local bool rb_held = false;
    u32 rb_guest_mode{};
    /// Guards gpu_modified_ranges, gpu_write_ticks, address_space writes and rb_in_flight.
    /// Lock order: rb_mutex before the memory tracker's region locks.
    std::mutex rb_mutex;
    std::condition_variable rb_cv;
    std::vector<RbInFlight> rb_in_flight;
    u64 rb_next_id{};
    std::mutex rb_ctx_mutex;
    std::vector<std::unique_ptr<RbContext>> rb_contexts;
    std::vector<RbContext*> rb_free_contexts;

    std::unique_ptr<FaultManager> fault_manager;
    std::unique_ptr<Buffer> bda_pagetable_buffer;
    bool fault_process_pending{};

    std::array<const Buffer*, NUM_ARENA_PAGES> address_space{};
    std::deque<Buffer> arenas;
    std::vector<ArenaBinds> pending_binds;
    Vulkan::Semaphore memory_semaphore;

    struct Backing : public Interval {
        vk::DeviceMemory memory;
        u64 offset;
        constexpr bool CanMergeWith(const Backing& other) const noexcept {
            return memory == other.memory && offset + (end - start) == other.offset;
        }
        constexpr Backing SubRange(u64 a, u64 b) const noexcept {
            return {{a, b}, memory, offset + (a - start)};
        }
    };
    IntervalList<Backing> resident_ranges;

    u32 arena_memory_type_index{};
    // nhlport: system-RAM fallback when the device-local arena allocation runs out of VRAM.
    u32 arena_memory_type_bits{};
    // nhlport: VRAM reserved at startup for arena backing (see EnsureResident).
    vk::DeviceMemory arena_pool{};
    u64 arena_pool_size{};
    u64 arena_pool_used{};
    std::optional<u32> arena_fallback_memory_type_index{};
    u32 block_size{};
    u32 block_shift{};
    u32 blocks_per_arena_page{};
    u32 blocks_per_arena_page_shift{};
};

} // namespace VideoCore
