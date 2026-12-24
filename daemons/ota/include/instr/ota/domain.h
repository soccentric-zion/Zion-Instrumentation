// ============================================================================
//  Arches Instrumentation
//
//  Copyright (C) 2026 SOCCENTRIC
//  Author: Sandesh Ghimire (sandesh@soccentric)
//
//  Licensed under AGPL-3.0-only; see the LICENSE file in the repository root.
//
//  NO WARRANTY:
//  This software is provided "AS IS", without warranty of any kind, either
//  express or implied, including but not limited to the warranties of
//  merchantability, fitness for a particular purpose, and non-infringement.
//  In no event shall SOCCENTRIC be liable for any claim, damages, or other
//  liability arising from the use of this software.
// ============================================================================
/**
 * @file daemons/ota/include/instr/ota/domain.h
 * @brief ota policy: version comparison, minimum version and maintenance windows (REQ §7.9)
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "instr/common/error.h"

namespace instr
{
/// @brief OTA daemon: client of Zion-OTA-Agent (§7.9, §11).
namespace ota
{
/// @brief Pure domain logic for this daemon: no transport, no sockets, fully unit-testable.
namespace domain
{

/// @brief OTA policy delivered by istate.
struct OtaConfig
{
    bool enabled = true;                ///< false refuses uploads and installs.
    std::string min_version = "0.0.0";  ///< Anti-rollback floor.
    /// @brief One maintenance window where unattended updates may be installed.
    struct Window
    {
        std::string day;     ///< "*" or weekday abbreviations "mon,sun".
        std::string start;   ///< "02:00" (UTC).
        std::string end;     ///< "04:00" (UTC).
    };
    std::vector<Window> windows;        ///< Empty = any time.
};

/// @brief Version comparison: dotted numeric with v-prefix tolerance ("1.2.10" > "1.2.9").
/// @param a First version.
/// @param b Second version.
/// @return Negative / zero / positive.
int compare_versions(const std::string& a, const std::string& b);

/// @brief Parse "HH:MM" into minutes since midnight.
/// @param text Time of day.
/// @return Minutes, or an error for anything else.
Result<int> parse_time_of_day(const std::string& text);

/// @brief True when an unattended install is permitted at this wall time.
/// @param windows Configured windows; empty means always.
/// @param wall_unix_s Current wall time.
/// @return True when permitted.
bool in_maintenance_window(const std::vector<OtaConfig::Window>& windows, int64_t wall_unix_s);

} // namespace domain
} // namespace ota
} // namespace instr
