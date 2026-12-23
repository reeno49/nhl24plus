// SPDX-FileCopyrightText: Copyright 2026 nhlport
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <memory>
#include <type_traits>

#include "common/logging/log.h"
#include "common/types.h"
#include "shader_recompiler/resource.h"
#include "video_core/amdgpu/cb_db_extent.h"
#include "video_core/amdgpu/regs_color.h"
#include "video_core/amdgpu/regs_depth.h"
#include "video_core/amdgpu/resource.h"
#include "video_core/speed_switch.h"
#include "video_core/texture_cache/texture_cache.h"

namespace VideoCore {

/// nhlport: keeps finished picture descriptions (ImageInfo + ImageViewInfo), keyed by the raw
/// guest registers they are computed from.
///
/// A description is a pure result of its key. No image ids or cache state are stored, so an entry
/// can't go stale and nothing has to be cleared; TextureCache::FindImage still runs every time.
/// GPU thread only.
class DescMemo {
    using ImageDesc = TextureCache::ImageDesc;
    using BindingType = TextureCache::BindingType;

    struct TextureKey {
        std::array<u64, 4> sharp;
        u64 flags;
        bool operator==(const TextureKey&) const = default;
    };
    /// Registers up to the FMASK address; what follows (clear colour) isn't part of a description.
    struct ColorKey {
        std::array<u32, 10> regs;
        u32 hint;
        bool operator==(const ColorKey&) const = default;
    };
    struct DepthKey {
        std::array<u32, 8> regs;
        u32 view;
        u32 depth_write;
        u64 htile_address;
        u64 hint;
        bool operator==(const DepthKey&) const = default;
    };
    static_assert(sizeof(AmdGpu::Image) == sizeof(TextureKey::sharp));
    static_assert(offsetof(AmdGpu::ColorBuffer, fmask_slice) == sizeof(ColorKey::regs));
    static_assert(sizeof(AmdGpu::DepthBuffer) == sizeof(DepthKey::regs));
    static_assert(sizeof(AmdGpu::DepthView) == sizeof(u32));

    template <typename Key>
    struct Entry {
        Key key{};
        u32 last_use{}; ///< number of the draw that used it last
        bool valid{};
        ImageViewInfo view{};
        ImageInfo info{};
    };

    static constexpr u32 NumSets = 512;
    static constexpr u32 NumWays = 2;
    static constexpr u32 NumTargetEntries = 4;

    template <typename Key>
    struct TargetSlot {
        std::array<Entry<Key>, NumTargetEntries> entries;
        u32 last{}; ///< entry of the previous draw, checked first
        u32 next{}; ///< entry to replace next
    };

    struct Tables {
        std::array<std::array<Entry<TextureKey>, NumWays>, NumSets> textures;
        std::array<TargetSlot<ColorKey>, AmdGpu::NUM_COLOR_BUFFERS> colors;
        TargetSlot<DepthKey> depth;
    };

public:
    DescMemo() {
        if (Speed::desc_memo_mode != Speed::Mode::Off) {
            tables = std::make_unique<Tables>();
        }
    }

    /// Call when the descriptions handed out so far are no longer needed (end of a draw).
    void NextDraw() {
        ++draw;
    }

    void Texture(ImageDesc* out, const AmdGpu::Image& sharp, const Shader::ImageResource& res) {
        const auto build = [&](ImageDesc* dst) { std::construct_at(dst, sharp, res); };
        if (!Active()) {
            build(out);
            return;
        }
        TextureKey key;
        std::memcpy(key.sharp.data(), &sharp, sizeof(key.sharp));
        key.flags = u64(res.is_depth) | u64(res.is_written) << 1 | u64(res.is_array) << 2;
        const auto type = res.is_written ? BindingType::Storage : BindingType::Texture;

        auto& set = tables->textures[SetOf(key)];
        for (auto& entry : set) {
            if (entry.valid && entry.key == key) {
                Use(out, entry, type, build);
                return;
            }
        }
        Speed::Count(Speed::memo_miss);
        // Replace the way that was idle for longer, but never one the current draw points at.
        auto& victim = !set[0].valid                                                  ? set[0]
                       : !set[1].valid                                                ? set[1]
                       : (draw - set[0].last_use) >= (draw - set[1].last_use) ? set[0]
                                                                                      : set[1];
        if (victim.valid && victim.last_use == draw) {
            build(out);
            return;
        }
        Store(out, victim, key, type, build);
    }

    void Color(ImageDesc* out, u32 slot, const AmdGpu::ColorBuffer& buffer,
               AmdGpu::CbDbExtent hint) {
        const auto build = [&](ImageDesc* dst) { std::construct_at(dst, buffer, hint); };
        if (!Active()) {
            build(out);
            return;
        }
        ColorKey key;
        std::memcpy(key.regs.data(), &buffer, sizeof(key.regs));
        key.hint = hint.raw;
        Target(out, tables->colors[slot], key, BindingType::RenderTarget, build);
    }

    void Depth(ImageDesc* out, const AmdGpu::DepthBuffer& buffer, AmdGpu::DepthView view,
               AmdGpu::DepthControl ctl, VAddr htile_address, AmdGpu::CbDbExtent hint) {
        const auto build = [&](ImageDesc* dst) {
            std::construct_at(dst, buffer, view, ctl, htile_address, hint);
        };
        if (!Active()) {
            build(out);
            return;
        }
        DepthKey key;
        std::memcpy(key.regs.data(), &buffer, sizeof(key.regs));
        std::memcpy(&key.view, &view, sizeof(key.view));
        key.depth_write = ctl.depth_write_enable;
        key.htile_address = htile_address;
        key.hint = hint.raw;
        Target(out, tables->depth, key, BindingType::DepthTarget, build);
    }

private:
    static bool Active() {
        return Speed::DescMemo() || Speed::desc_memo_verify;
    }

    static u32 SetOf(const TextureKey& key) {
        // Only picks the set; the key itself is always compared in full.
        u64 h = key.sharp[0] * 0x9E3779B97F4A7C15ull;
        h ^= (key.sharp[1] + key.flags) * 0xC2B2AE3D27D4EB4Full;
        h ^= (key.sharp[2] ^ (key.sharp[3] << 7)) * 0x165667B19E3779F9ull;
        h ^= h >> 32;
        h *= 0x9E3779B97F4A7C15ull;
        return u32(h >> 40) % NumSets;
    }

    /// A target slot is described once per draw, so its older entries are free to be replaced.
    template <typename Key, typename Build>
    void Target(ImageDesc* out, TargetSlot<Key>& slot, const Key& key, BindingType type,
                const Build& build) {
        if (auto& last = slot.entries[slot.last]; last.valid && last.key == key) {
            Use(out, last, type, build);
            return;
        }
        for (u32 i = 0; i < NumTargetEntries; ++i) {
            if (slot.entries[i].valid && slot.entries[i].key == key) {
                slot.last = i;
                Use(out, slot.entries[i], type, build);
                return;
            }
        }
        Speed::Count(Speed::memo_miss);
        slot.last = slot.next;
        slot.next = (slot.next + 1) % NumTargetEntries;
        Store(out, slot.entries[slot.last], key, type, build);
    }

    template <typename Key, typename Build>
    void Use(ImageDesc* out, Entry<Key>& entry, BindingType type, const Build& build) {
        Speed::Count(Speed::memo_hit);
        entry.last_use = draw;
        if (Speed::desc_memo_verify) [[unlikely]] {
            // Use the fresh description, only compare the stored one with it.
            build(out);
            if (!Same(entry.info, out->Info()) || !(entry.view == out->view_info) ||
                type != out->type) {
                Speed::Count(Speed::memo_diff);
                const u64 n = Speed::memo_diff.load(std::memory_order_relaxed);
                if (n <= 50 || n % 5000 == 0) {
                    LOG_ERROR(Render, "description memo differs #{}: type {} {}x{} {} @ {:#x}", n,
                              static_cast<u32>(type), out->Info().size.width,
                              out->Info().size.height, vk::to_string(out->Info().pixel_format),
                              out->Info().guest_address);
                }
            }
            return;
        }
        std::construct_at(out, &entry.info, entry.view, type);
    }

    template <typename Key, typename Build>
    void Store(ImageDesc* out, Entry<Key>& entry, const Key& key, BindingType type,
               const Build& build) {
        build(out);
        entry.key = key;
        entry.last_use = draw;
        entry.valid = true;
        entry.view = out->view_info;
        entry.info = out->Info();
    }

    static bool Same(const ImageInfo& a, const ImageInfo& b) {
        if (a.resources != b.resources) {
            return false;
        }
        // Levels that don't exist are never filled in, so they can't be compared.
        for (u32 i = 0; i < std::min<u32>(a.resources.levels, MAX_MIPS); ++i) {
            const auto& ma = a.mips_layout[i];
            const auto& mb = b.mips_layout[i];
            if (ma.size != mb.size || ma.pitch != mb.pitch || ma.height != mb.height ||
                ma.offset != mb.offset) {
                return false;
            }
        }
        const auto& pa = a.props;
        const auto& pb = b.props;
        return a.meta_info.cmask_addr == b.meta_info.cmask_addr &&
               a.meta_info.fmask_addr == b.meta_info.fmask_addr &&
               a.meta_info.htile_addr == b.meta_info.htile_addr &&
               a.meta_info.htile_clear_mask == b.meta_info.htile_clear_mask &&
               a.meta_info.cmask_size == b.meta_info.cmask_size &&
               pa.is_volume == pb.is_volume && pa.is_tiled == pb.is_tiled &&
               pa.is_pow2 == pb.is_pow2 && pa.is_block == pb.is_block &&
               pa.is_depth == pb.is_depth && pa.has_stencil == pb.has_stencil &&
               a.pixel_format == b.pixel_format && a.type == b.type && a.size == b.size &&
               a.num_bits == b.num_bits && a.num_samples == b.num_samples && a.pitch == b.pitch &&
               a.tile_mode == b.tile_mode && a.array_mode == b.array_mode &&
               a.micro_tiled_mips == b.micro_tiled_mips && a.guest_address == b.guest_address &&
               a.guest_size == b.guest_size && a.bank_swizzle == b.bank_swizzle &&
               a.alt_tile == b.alt_tile && a.stencil_addr == b.stencil_addr &&
               a.stencil_size == b.stencil_size;
    }

    std::unique_ptr<Tables> tables;
    u32 draw{1};
};

} // namespace VideoCore
