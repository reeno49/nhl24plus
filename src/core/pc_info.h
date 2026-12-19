// nhl24plus: PC-info block at the top of the game log (shad_log.txt).
#pragma once

#include <string>

namespace PcInfo {
/// Writes the block with LOG_INFO. Every query is guarded: a failure prints "unknown".
void WriteHeader(const std::string& game_app_ver, const std::string& game_id);
} // namespace PcInfo
