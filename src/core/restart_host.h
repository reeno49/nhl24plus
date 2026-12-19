// SPDX-FileCopyrightText: Copyright 2026 NHL 24+
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#ifdef _WIN32

#include <optional>

/// Lets the game restart itself without whoever started it noticing. RecompLauncher stops following
/// a game whose first process closes after more than three minutes, so on a start that may need a
/// restart this process stays behind and runs the game in a second one.
namespace RestartHost {

/// The exit code with which a hosted game asks to be started again.
constexpr int RestartCode = 103;

/// Whether this process is the game started by Run().
bool IsHosted();

/// Starts this program again with the same arguments, folder and environment, and once more each
/// time it asks for a restart. Returns the game's exit code once it has ended, or nothing when it
/// couldn't be started.
std::optional<int> Run();

/// A question with two buttons, on top of a full-screen game too. True for the first button.
bool Ask(const wchar_t* title, const wchar_t* text, const wchar_t* yes, const wchar_t* no);

} // namespace RestartHost

#endif
