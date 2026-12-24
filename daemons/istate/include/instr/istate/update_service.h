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
 * @file daemons/istate/include/instr/istate/update_service.h
 * @brief OS updates as istate offers them: status, upload and actions, all relayed to the ota spoke (REQ §7.9)
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#pragma once
#include <functional>
#include <memory>
#include <string>

#include "instr/common/json.h"
#include "instr/istate/package_source.h"
#include "instr/istate/update_flow.h"

namespace instr
{
/// @brief istate: /pst owner, spoke orchestrator and HQ northbound bridge (R4, §7.1).
namespace istate
{

class IstateCore;

/// @brief Relays update calls to the ota spoke, which passes them to Zion-OTA-Agent.
class UpdateService : public UpdateBackend
{
  public:
    /// @brief Bind the service.
    /// @param core Hub core; must outlive this.
    explicit UpdateService(IstateCore& core) : core_(core)
    {
    }

    /// @brief The spoke's "status" document.
    /// @return JSON, or Unavailable when the ota daemon is not there.
    Result<JValue> status() override;
    /// @brief Send a package to the agent; blocks until it is staged and inspected.
    /// @param filename Informational.
    /// @param size_bytes Package size.
    /// @param sha256 Expected digest, lowercase hex; empty = not checked, and no resume.
    /// @param source The package.
    /// @param keep_going Polled while waiting; false aborts.
    /// @param unblock Makes a hanging read of the source return; may be null.
    /// @return The spoke's "upload" document.
    Result<JValue> upload(const std::string& filename, uint64_t size_bytes, const std::string& sha256, std::shared_ptr<PackageSource> source, const std::function<bool()>& keep_going, const std::function<void()>& unblock);
    /// @brief Same, for a source that never hangs.
    Result<JValue> upload(const std::string& filename, uint64_t size_bytes, const std::string& sha256, std::shared_ptr<PackageSource> source, const std::function<bool()>& keep_going) override
    {
        return upload(filename, size_bytes, sha256, std::move(source), keep_going, nullptr);
    }
    /// @brief Run another spoke command.
    /// @param op Command name.
    /// @param args Its arguments.
    Result<JValue> command(const std::string& op, const JValue& args) override;
    /// @brief An operator's action from the local UI; audited.
    /// @param action install / cancel / reboot / confirm / rollback / discard.
    /// @param package_id Staged package, for install and discard.
    /// @param actor Who asked.
    /// @return The spoke's answer, or why it was refused.
    Result<JValue> action(const std::string& action, const std::string& package_id, const std::string& actor);
    /// @brief Packages offered to the spoke at the moment.
    TransferTable& transfers()
    {
        return transfers_;
    }

  private:
    IstateCore& core_;          ///< Hub core.
    TransferTable transfers_;   ///< Offered packages.
};

} // namespace istate
} // namespace instr
