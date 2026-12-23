// SPDX-FileCopyrightText: Copyright 2026 nhlport
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <string_view>
#include "common/types.h"

// nhlport: switches for speed work that has to prove itself inside one match.
//
//   NHLPORT_FIRST_SHELF  exact picture matches are looked up in the page of their start address only
//   NHLPORT_DESC_MEMO    finished picture descriptions are kept, keyed by the raw guest registers
//
// Values: 1 / unset = on, 0 = off, "alt" = flips during play, "verify" = old and new way both run,
// the old answer is used and differences are counted.
// On by default since 2026-12-22: 0 differences in 226M lookups, about 10% less CPU time per draw
// in busy scenes of one match.
//
// With "alt", time is cut into 2 second steps and the switches follow a four step pattern in which
// only one of them changes at a time: none, first, both, second. Each is on half of the time, so
// one match gives the effect of each piece and of both together. The state is written to the last
// columns of nhl24_frames.csv.
namespace VideoCore::Speed {

enum class Mode : u32 { Off, On, Alt, Verify };

inline Mode ParseMode(const char* name) {
    const char* v = std::getenv(name);
    const std::string_view s{v ? v : ""};
    if (s == "0") {
        return Mode::Off;
    }
    if (s == "alt") {
        return Mode::Alt;
    }
    if (s == "verify") {
        return Mode::Verify;
    }
    return Mode::On;
}

inline const Mode first_shelf_mode = ParseMode("NHLPORT_FIRST_SHELF");
inline const Mode desc_memo_mode = ParseMode("NHLPORT_DESC_MEMO");
inline const bool first_shelf_verify = first_shelf_mode == Mode::Verify;
inline const bool desc_memo_verify = desc_memo_mode == Mode::Verify;
inline const bool any_alt = first_shelf_mode == Mode::Alt || desc_memo_mode == Mode::Alt;

/// Current state. Changed by the GPU thread between two frames only.
inline std::atomic<bool> first_shelf{first_shelf_mode == Mode::On};
inline std::atomic<bool> desc_memo{desc_memo_mode == Mode::On};

// Counters (GPU thread writes, diagnostics read).
inline std::atomic<u64> finds{0};      ///< picture lookups while a first-shelf mode is active
inline std::atomic<u64> finds_long{0}; ///< ... without an exact match: the full walk was needed
inline std::atomic<u64> shelf_diff{0}; ///< verify: first shelf and full walk disagreed
inline std::atomic<u64> memo_hit{0};   ///< description found
inline std::atomic<u64> memo_miss{0};  ///< description built
inline std::atomic<u64> memo_diff{0};  ///< verify: stored and fresh description differ

/// Only the GPU thread writes these, so no locked instruction is needed.
inline void Count(std::atomic<u64>& counter) {
    counter.store(counter.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
}

inline bool FirstShelf() {
    return first_shelf.load(std::memory_order_relaxed);
}

inline bool DescMemo() {
    return desc_memo.load(std::memory_order_relaxed);
}

/// State for the frame log: bit 0 first shelf, bit 1 description memo.
inline u32 StateBits() {
    return (FirstShelf() ? 1u : 0u) | (DescMemo() ? 2u : 0u);
}

/// GPU thread, at a frame boundary.
inline void NextFrame() {
    if (!any_alt) {
        return;
    }
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    const u64 step = u64(std::chrono::duration_cast<std::chrono::seconds>(now).count()) / 2 % 4;
    if (first_shelf_mode == Mode::Alt) {
        first_shelf.store(step == 1 || step == 2, std::memory_order_relaxed);
    }
    if (desc_memo_mode == Mode::Alt) {
        desc_memo.store(step == 2 || step == 3, std::memory_order_relaxed);
    }
}

} // namespace VideoCore::Speed
