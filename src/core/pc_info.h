// nhl24plus: PC-info block at the top of the game log (shad_log.txt).
#pragma once

#include <string>
#include <string_view>

namespace PcInfo {
/// Writes the block with LOG_INFO. Every query is guarded: a failure prints "unknown".
void WriteHeader(const std::string& game_app_ver, const std::string& game_id);

/// One log line with the time of day and the time since the game started, for milestones only
/// (never per frame or per draw): "[run 00:01:23 | 14:03:22] text".
void Milestone(std::string_view text);

/// The game created a hang report file (*_hang.st.dat). Counts distinct names and logs each one.
void NoteHang(std::string_view guest_path);

/// "This run lasted ..., hang reports N" line, for the end of the log.
void LogRunEnd();

/// Save lines at normal level, and a watch for a profile that stays open for a long time.
void SaveOpened(std::string_view dir_name);
void SaveClosed(std::string_view dir_name);
} // namespace PcInfo
