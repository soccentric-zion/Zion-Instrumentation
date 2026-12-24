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
 * @file daemons/networkd/include/instr/networkd/domain.h
 * @brief owns everything network-adjacent (REQ §7.2, R8). Domain logic:
 *
 * plans, firewall, remote-access windows, tunnel guard, time daemons, and
 * failover ranking. Pure classes; the platform applies rendered plans.
 *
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
/// @brief networkd: network settings, firewall and remote access (§7.2).
namespace networkd
{
/// @brief Pure domain logic for this daemon: no transport, no sockets, fully unit-testable.
namespace domain
{

/// @brief One remote-access SSH window (time-boxed, attributed).
struct SshWindow
{
    std::string operator_name;         ///< Who opened it.
    int64_t opened_unix_s = 0;         ///< Opening time.
    int64_t expires_unix_s = 0;        ///< Automatic expiry.
    bool active = true;                ///< False once closed or expired.
};

/// @brief Remote access: off by default, time-boxed, attributed, audited.
class RemoteAccessManager
{
  public:
    /// @brief Open a window; expires automatically.
    ///
    /// Logged as an alarm the customer can see (netd_remote_access_opened).
    ///
    /// @param operator_name Who requested it.
    /// @param ttl_s Requested lifetime (clamped to max_ttl_s).
    /// @param now_unix_s Current wall time.
    /// @return The opened window, or an error when access is disabled.
    Result<SshWindow> open(const std::string& operator_name, uint64_t ttl_s, int64_t now_unix_s);
    /// @brief Expire windows whose TTL elapsed.
    /// @return The windows expired by this sweep.
    /// @param now_unix_s Current wall time.
    std::vector<SshWindow> sweep(int64_t now_unix_s);
    /// @brief Windows still open at @p now_unix_s.
    /// @param now_unix_s Current wall time.
    /// @return Windows still open.
    std::vector<SshWindow> active(int64_t now_unix_s) const;
    /// @brief True when any window is open.
    /// @param now_unix_s Current wall time.
    /// @return True when any window is open.
    bool any_active(int64_t now_unix_s) const;
    /// @brief Close every window immediately.
    void close_all();
    /// @brief Upper bound on a window; longer requests are clamped, never granted (§7.2).
    /// @param s Window cap in seconds.
    void set_max_ttl_s(uint64_t s)
    {
        max_ttl_s_ = s;
    }
    /// @brief Configured window cap.
    uint64_t max_ttl_s() const
    {
        return max_ttl_s_;
    }

  private:
    std::vector<SshWindow> windows_;      ///< Open (and recently closed) windows.
    uint64_t max_ttl_s_ = 8 * 3600;      ///< Maximum window lifetime.
};

/// @brief An interface and its preference.
struct RankedInterface
{
    std::string name;           ///< Interface name.
    uint32_t metric = 100;      ///< Route metric, lower is preferred.
};

/// @brief One interface's reachability probe result.
struct Reachability
{
    std::string iface;          ///< Interface probed.
    bool reachable = false;     ///< Whether the probe succeeded.
    uint64_t rtt_ms = 0;        ///< Round-trip time.
};

/// @brief Connectivity / failover ranking over configured interfaces.
class ConnectivityRanker
{
  public:
    /// @brief Rank reachable interfaces by metric, unreachable last.
    /// @param cfgs Configured interfaces with their metric.
    /// @param probes Probe results per interface.
    /// @return Interface names, best first.
    static std::vector<std::string> rank(const std::vector<RankedInterface>& cfgs, const std::vector<Reachability>& probes);
};

} // namespace domain
} // namespace networkd
} // namespace instr
