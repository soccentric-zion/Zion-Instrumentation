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
 * @file daemons/istate/include/instr/istate/hq_config.h
 * @brief Configuration pushed by HQ: verified, applied all or nothing, and reported.
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#pragma once
#include <functional>
#include <mutex>
#include <string>

#include "instr/common/error.h"
#include "zionhq/agent.pb.h"

namespace instr
{
/// @brief istate: /pst owner, spoke orchestrator and HQ northbound bridge (R4, §7.1).
namespace istate
{

class IstateCore;

/// @brief Applies HQ's configuration. Callable from any thread.
class HqConfig
{
  public:
    /// @brief The pairing a push is checked against.
    struct Trust
    {
        std::string device_id;       ///< Who this device is to HQ.
        std::string signing_key;     ///< Raw Ed25519 public key from pairing; empty refuses every push.
        uint64_t revision = 0;       ///< Last revision handled.
    };
    /// @brief Bind it.
    /// @param core Hub core; must outlive this.
    /// @param trust Reads the pairing.
    /// @param set_revision Stores the last revision handled.
    HqConfig(IstateCore& core, std::function<Trust()> trust, std::function<Error(uint64_t)> set_revision);

    /// @brief Check, apply and report a push.
    ///
    /// Every document is checked before any is stored. Settings changed on the
    /// device stay and are named in the report. Nothing is reported when the
    /// push could not be handled now; HQ sends it again.
    /// @param push As received.
    void receive(const zionhq::agent::ConfigPush& push);
    /// @brief Report a push whose network settings were on trial, once that has ended.
    void tick();
    /// @brief The configuration is gone, and with it what HQ applied.
    void reset();

  private:
    /// @brief The last push that was applied; survives a restart.
    struct Record
    {
        zionhq::agent::ConfigReport report;   ///< What HQ is told.
        std::string change_id;                ///< Network change on trial; empty when the report is final.
    };
    std::string path() const;
    void load();
    Error save();
    void tick_locked();
    bool send(const zionhq::agent::ConfigReport& report);

    IstateCore& core_;                                ///< Hub core.
    std::function<Trust()> trust_;                    ///< The pairing.
    std::function<Error(uint64_t)> set_revision_;     ///< Stores the revision.
    std::mutex mu_;                                   ///< One push at a time; guards last_.
    Record last_;                                     ///< See Record.
};

} // namespace istate
} // namespace instr
