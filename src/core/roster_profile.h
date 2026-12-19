// SPDX-FileCopyrightText: Copyright 2026 NHL 24+
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

/// The active roster in the game's own profile save (Profile0: DATA + INDEX). Works on bytes only
/// and depends on nothing else, so it can be checked against the launcher's C# code
/// (NHL24Launcher.cs, PatchProfile), whose output it matches byte for byte.
namespace RosterProfile {

using Bytes = std::vector<std::uint8_t>;

std::uint32_t Xxh32(const Bytes& data);

/// Switches a profile that uses the game's own roster to the custom roster in slot 0
/// (RosterCustom0). Returns "" when new_data and new_index hold the changed profile, "already"
/// when it uses a custom roster as it is, and otherwise why it was left alone.
std::string Patch(const Bytes& data, const Bytes& index, Bytes& new_data, Bytes& new_index);

/// Whether the save's index fits its data, which it doesn't when one of them was cut off.
bool IsWhole(const Bytes& data, const Bytes& index);

/// Whether the profile can be read and uses the custom roster in slot 0.
bool UsesCustomSlot0(const Bytes& data, const Bytes& index);

/// Whether the player still has the game's first-time screens ahead. The game doesn't load a custom
/// roster until a start after those. Nothing when the profile can't be read.
std::optional<bool> IsFirstBoot(const Bytes& data, const Bytes& index);

} // namespace RosterProfile
