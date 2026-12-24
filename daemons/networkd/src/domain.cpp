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
 * @file daemons/networkd/src/domain.cpp
 * @brief networkd domain implementation (REQ §7.2, R8): plan rendering, firewall rules, remote-access windows, tunnel guard, time daemon state, and failover ranking.
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include "instr/networkd/domain.h"

#include <algorithm>
#include <map>

namespace instr
{
/// @brief networkd: network settings, firewall and remote access (§7.2).
namespace networkd
{
/// @brief Pure domain logic for this daemon: no transport, no sockets, fully unit-testable.
namespace domain
{

/// @brief Open a time-boxed, clamped SSH window.
/// @param operator_name Who requested the window.
/// @param ttl_s Requested lifetime (clamped to the cap).
/// @param now_unix_s Current wall time.
/// @return The opened window, or an error.
Result<SshWindow> RemoteAccessManager::open(const std::string& operator_name, uint64_t ttl_s, int64_t now_unix_s)
{
    if (operator_name.empty()) return Result<SshWindow>::fail(Errc::InvalidArgument, "remote access must be attributed to a named operator", "");
    if (ttl_s == 0 || ttl_s > 24ull * 3600) return Result<SshWindow>::fail(Errc::InvalidArgument, "ttl must be 1s..24h", "");
    // Clamp to the configured ceiling rather than refusing: the operator still
    // gets access, just not for longer than policy allows (§7.2).
    if (max_ttl_s_ > 0 && ttl_s > max_ttl_s_) ttl_s = max_ttl_s_;
    SshWindow w;
    w.operator_name = operator_name;
    w.opened_unix_s = now_unix_s;
    w.expires_unix_s = now_unix_s + int64_t(ttl_s);
    w.active = true;
    windows_.push_back(w);
    return Result<SshWindow>::good(w);
}

/// @brief Expire windows whose TTL elapsed.
/// @param now_unix_s Current wall time.
/// @return The windows expired by this sweep.
std::vector<SshWindow> RemoteAccessManager::sweep(int64_t now_unix_s)
{
    std::vector<SshWindow> expired;
    for (auto& w : windows_)
    {
        if (w.active && now_unix_s >= w.expires_unix_s)
        {
            w.active = false;
            expired.push_back(w);
        }
    }
    return expired;
}

/// @brief Windows still open.
/// @param now_unix_s Current wall time.
/// @return Windows still open.
std::vector<SshWindow> RemoteAccessManager::active(int64_t now_unix_s) const
{
    std::vector<SshWindow> out;
    for (const auto& w : windows_)
        if (w.active && now_unix_s < w.expires_unix_s) out.push_back(w);
    return out;
}

/// @brief True when any window is open.
/// @param now_unix_s Current wall time.
/// @return True when any window is open.
bool RemoteAccessManager::any_active(int64_t now_unix_s) const
{
    return !active(now_unix_s).empty();
}

/// @brief Close every window immediately.
void RemoteAccessManager::close_all()
{
    for (auto& w : windows_) w.active = false;
}

/// @brief Rank interfaces: reachable by metric, unreachable last.
/// @param cfgs Configured interfaces with their metric.
/// @param probes Probe results per interface.
/// @return Interface names, best first.
std::vector<std::string> ConnectivityRanker::rank(const std::vector<RankedInterface>& cfgs, const std::vector<Reachability>& probes)
{
    std::map<std::string, uint32_t> prio;
    for (const auto& c : cfgs) prio[c.name] = c.metric;
    std::vector<std::string> out;
    std::map<std::string, bool> reach;
    for (const auto& p : probes) reach[p.iface] = p.reachable;
    std::vector<std::pair<uint32_t, std::string>> ranked;
    for (const auto& kv : prio)
    {
        auto rit = reach.find(kv.first);
        bool r = (rit != reach.end()) ? rit->second : false;
        // Unreachable interfaces rank last: add a large penalty.
        uint32_t key = kv.second + (r ? 0 : 100000);
        ranked.emplace_back(key, kv.first);
    }
    std::sort(ranked.begin(), ranked.end());
    for (const auto& kv : ranked) out.push_back(kv.second);
    return out;
}

} // namespace domain
} // namespace networkd
} // namespace instr
