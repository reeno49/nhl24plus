// SPDX-FileCopyrightText: Copyright 2026 nhlport
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// nhlport stage 20: the recording build for profile-guided optimization (cmake -DNHLPORT_PGO=GEN).
// The compiler's counters are normally written by an atexit handler, but the emulator leaves with
// quick_exit, so they are written from here: once a minute and at exit. Empty in normal builds.
namespace Common::Pgo {
#ifdef NHLPORT_PGO_GEN
void Start(const char* file);
void Write();
#else
inline void Start(const char*) {}
inline void Write() {}
#endif
} // namespace Common::Pgo
