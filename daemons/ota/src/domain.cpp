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
 * @file daemons/ota/src/domain.cpp
 * @brief ota policy: version comparison, minimum version and maintenance windows (REQ §7.9)
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include "instr/ota/domain.h"

#include <algorithm>
#include <cctype>
#include <ctime>
#include <sstream>

namespace instr
{
/// @brief OTA daemon: client of Zion-OTA-Agent (§7.9, §11).
namespace ota
{
/// @brief Pure domain logic for this daemon: no transport, no sockets, fully unit-testable.
namespace domain
{

/// @brief Dotted-numeric version comparison with v-prefix tolerance.
/// @param a First version.
/// @param b Second version.
/// @return Negative / zero / positive.
int compare_versions(const std::string& a, const std::string& b)
{
    auto split = [](const std::string& s) {
        std::vector<uint64_t> out;
        std::istringstream ss(!s.empty() && (s[0] == 'v' || s[0] == 'V') ? s.substr(1) : s);
        std::string part;
        while (std::getline(ss, part, '.'))
        {
            uint64_t v = 0;
            for (char c : part)
            {
                if (!std::isdigit(static_cast<unsigned char>(c))) break; // "3-rc1" compares as 3
                v = v * 10 + uint64_t(c - '0');
            }
            out.push_back(v);
        }
        return out;
    };
    auto va = split(a);
    auto vb = split(b);
    const size_t n = std::max(va.size(), vb.size());
    va.resize(n);
    vb.resize(n);
    if (va == vb) return 0;
    return va < vb ? -1 : 1;
}

/// @brief Parse "HH:MM" into minutes since midnight.
/// @param text Time of day.
/// @return Minutes, or an error for anything else.
Result<int> parse_time_of_day(const std::string& text)
{
    auto digit = [&](size_t i) { return std::isdigit(static_cast<unsigned char>(text[i])) != 0; };
    if (text.size() != 5 || text[2] != ':' || !digit(0) || !digit(1) || !digit(3) || !digit(4)) return Result<int>::fail(Errc::InvalidArgument, "time must be HH:MM, got '" + text + "'", "maintenance window");
    const int h = (text[0] - '0') * 10 + (text[1] - '0');
    const int m = (text[3] - '0') * 10 + (text[4] - '0');
    if (h > 24 || m > 59 || (h == 24 && m != 0)) return Result<int>::fail(Errc::InvalidArgument, "no such time of day '" + text + "'", "maintenance window");
    return Result<int>::good(h * 60 + m);
}

/// @brief True when an unattended install is permitted at this wall time.
/// @param windows Configured windows; empty means always.
/// @param wall_unix_s Current wall time.
/// @return True when permitted.
bool in_maintenance_window(const std::vector<OtaConfig::Window>& windows, int64_t wall_unix_s)
{
    if (windows.empty()) return true;
    std::time_t t = wall_unix_s;
    struct std::tm tm;
    gmtime_r(&t, &tm);
    static const char* days[] = {"sun", "mon", "tue", "wed", "thu", "fri", "sat"};
    const int now_min = tm.tm_hour * 60 + tm.tm_min;
    auto day_matches = [](const std::string& spec, const std::string& day) {
        if (spec == "*") return true;
        std::istringstream ss(spec);
        std::string d;
        while (std::getline(ss, d, ','))
            if (d == day) return true;
        return false;
    };
    for (const auto& w : windows)
    {
        const auto start = parse_time_of_day(w.start);
        const auto end = parse_time_of_day(w.end);
        if (!start.ok() || !end.ok()) continue; // refused when the config was applied
        const bool today = day_matches(w.day, days[tm.tm_wday]);
        if (*start <= *end)
        {
            if (today && now_min >= *start && now_min < *end) return true;
            continue;
        }
        // Past midnight ("22:00" to "04:00"): the day names the evening it opens.
        const bool yesterday = day_matches(w.day, days[(tm.tm_wday + 6) % 7]);
        if ((today && now_min >= *start) || (yesterday && now_min < *end)) return true;
    }
    return false;
}

} // namespace domain
} // namespace ota
} // namespace instr
