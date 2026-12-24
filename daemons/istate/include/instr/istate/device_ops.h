// ============================================================================
//  Zion Instrumentation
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
 * @file daemons/istate/include/instr/istate/device_ops.h
 * @brief what HQ may have done to this device: update, backup, restore, factory reset (REQ §7.9, §7.10, §6.1)
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#pragma once
#include <atomic>
#include "instr/istate/update_flow.h"

namespace instr
{
/// @brief istate: /pst owner, spoke orchestrator and HQ northbound bridge (R4, §7.1).
namespace istate
{

class IstateCore;

/// @brief The functions behind HQ's device commands. Callable from any thread.
class DeviceOps
{
  public:
    /// @brief Bind the operations.
    /// @param core Hub core; must outlive this.
    explicit DeviceOps(IstateCore& core);

    /// @brief Continue an update an earlier run left. Called at the end of boot.
    void start();
    /// @brief Announce stop() without waiting.
    void begin_stop();
    /// @brief Stop; an update stays on record.
    void stop();

    /// @brief Would an update be accepted now? Ask before downloading it.
    /// @param req The update.
    /// @return ok(), Busy during another install or an unconfirmed trial, Unavailable without the OTA agent.
    Error can_update(const UpdateRequest& req);
    /// @brief Install an OS update: check, stage, install, reboot, follow the trial.
    ///
    /// Returns once the update is accepted. Everything after that is reported to
    /// the sink, across the reboot, until Confirmed, Failed or RolledBack.
    /// @param req The update; req.path names the downloaded file, which is deleted when done with.
    /// @param source The package instead of a file.
    /// @return ok(), or why it was refused; a refusal is not reported to the sink.
    Error apply_update(const UpdateRequest& req, std::shared_ptr<PackageSource> source = nullptr);
    /// @brief Receive update reports. An end result that was never stored is sent again at once.
    /// @param sink Returns true once the report is stored for delivery.
    void set_update_sink(UpdateFlow::Sink sink);
    /// @brief The current or last update; its command_id tells a repeated command from a new one.
    UpdateReport last_update() const;
    /// @brief True from acceptance until the update has ended.
    bool updating() const;

    /// @brief Make a backup and put a copy where istate can send it from.
    ///
    /// The archive is encrypted with a key that never leaves the device.
    /// @param path File to write (0600), for example in the transfer directory. The caller deletes it.
    /// @return The archive's name.
    Result<std::string> take_backup(const std::string& path);
    /// @brief Restore a downloaded backup: everything is checked first, then all of it applied or nothing.
    /// @param path The archive. The caller deletes it.
    /// @return ok(), or why nothing was changed.
    Error restore(const std::string& path);
    /// @brief Factory reset: settings, HQ pairing, web accounts, logs and backups go; the identity stays.
    ///
    /// The order is stored and the device restarts kRestartDelay later, so that
    /// the answer still gets out. Should the restart be refused, the reset
    /// happens at the next one.
    /// @param actor Who asked.
    /// @return ok() once ordered, Busy during an update.
    Error factory_reset(const std::string& actor);
    /// @brief System reset: settings, logs and state go; HQ pairing, web accounts and backups stay.
    ///
    /// Ordered and carried out like a factory reset. The next start reports it.
    /// @param actor Who asked.
    /// @return ok() once ordered, Busy during an update.
    Error system_reset(const std::string& actor);
    /// @brief Restart or switch off the device with a clean shutdown.
    /// @param action "reboot" or "poweroff".
    /// @param actor Who asked.
    /// @return ok() once systemd has accepted it, Busy while an update is written to the other slot.
    Error power(const std::string& action, const std::string& actor);
    /// @brief Restart for a reset when it is due. Called about once a second.
    void tick();

  private:
    static constexpr uint64_t kRestartDelay = 3'000'000'000ull;   ///< Nanoseconds.
    std::atomic<uint64_t> restart_at_ns_{0};   ///< Monotonic time of the restart, 0 = none.
    IstateCore& core_;    ///< Hub core.
    UpdateFlow flow_;     ///< The update in progress.
};

} // namespace istate
} // namespace instr
