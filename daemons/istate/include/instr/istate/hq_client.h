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
 * @file daemons/istate/include/instr/istate/hq_client.h
 * @brief Everything istate does with HQ: the link, HQ's commands, and what the local UI may ask.
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#pragma once
#include <atomic>
#include <memory>
#include <string>

#include "instr/istate/hq_commands.h"
#include "instr/istate/hq_config.h"
#include "instr/istate/hq_link.h"
#include "instr/istate/http_transfer.h"

namespace instr
{
/// @brief istate: /pst owner, spoke orchestrator and HQ northbound bridge (R4, §7.1).
namespace istate
{

class IstateCore;

/// @brief Connects the hub core to HQ. The only part of the suite that talks to it.
class HqClient final : public HqCommandContext
{
  public:
    /// @brief Changed only by tests.
    struct Options
    {
        HqLinkTiming timing;                 ///< Link delays.
        TransferOptions transfer;            ///< Download and upload settings; the pairing CA is added.
        std::string system_ca_file = "/etc/ssl/certs/ca-certificates.crt";   ///< Trusted when pairing gave no CA.
        std::string os_release = "/etc/os-release";   ///< Where the OS version is read.
        double daemon_wait_s = 60;           ///< How long a command waits for the daemon it needs, for example after a restart.
        double upload_url_timeout_s = 600;   ///< How long to wait for HQ's upload address.
    };
    /// @brief Bind the client and register it with the core.
    /// @param core Hub core; must outlive this.
    /// @param opts See Options.
    HqClient(IstateCore& core, Options opts);
    /// @brief Same, with default options.
    explicit HqClient(IstateCore& core);
    ~HqClient() override;
    HqClient(const HqClient&) = delete;
    HqClient& operator=(const HqClient&) = delete;

    /// @brief Start the link and the command thread; call after the core has booted.
    void start();
    /// @brief Stop both. Unfinished commands resume at the next start.
    void stop();

    /// @brief Pair with HQ, see HqLink::pair(). Audited.
    /// @param endpoint HQ address.
    /// @param token Single-use token.
    /// @param ca_pem Private CA, or empty.
    /// @param actor Who asked.
    HqLink::PairResult pair(const std::string& endpoint, const std::string& token, const std::string& ca_pem, const std::string& actor);
    /// @brief Leave HQ and forget everything about it. Audited.
    /// @param actor Who asked.
    /// @return ok(), NotFound when not paired, or the storage error.
    Error unpair(const std::string& actor);
    /// @brief The link's state.
    /// @return The status.
    HqLink::Status status() const
    {
        return link_->status();
    }

    /// @brief Configuration pushed by HQ.
    /// @return The configuration.
    HqConfig& config()
    {
        return *config_;
    }

  private:
    Result<JValue> relay(const std::string& daemon, const std::string& op, const JValue& args, double timeout_s) override;
    Error download(const DownloadRequest& req, const HttpTransfer::Progress& progress) override;
    Error upload_backup(const std::string& command_id, const std::string& path) override;
    std::string transfer_dir() const override;
    void report_update(const zionhq::agent::UpdateProgress& progress) override;
    void finish(const std::string& command_id, const CommandOutcome& outcome) override;
    bool stopping() const override
    {
        return stopping_;
    }

    zionhq::agent::DeviceIdentity identity() const;
    HttpTransfer transfer() const;
    Error wait_for_daemon(const std::string& daemon) const;
    CommandOutcome take_backup(const zionhq::agent::Command& cmd);
    CommandOutcome restore(const zionhq::agent::Command& cmd);
    CommandOutcome apply_update(const zionhq::agent::Command& cmd);
    CommandOutcome factory_reset();

    IstateCore& core_;                       ///< Hub core.
    Options opts_;                           ///< Settings.
    std::atomic<bool> stopping_{true};       ///< stop() was called, or start() not yet.
    std::unique_ptr<HqLink> link_;           ///< The stream to HQ.
    std::unique_ptr<HqCommands> commands_;   ///< HQ's commands.
    std::unique_ptr<HqConfig> config_;   ///< Configuration pushes.
};

} // namespace istate
} // namespace instr
