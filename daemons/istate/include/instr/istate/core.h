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
 * @file daemons/istate/include/instr/istate/core.h
 * @brief the hub core (REQ §7.1). Owns system state, provisioning,
 *
 * persistent configuration, orchestration, and every external interface
 * (R2: the only process with an external interface).
 *
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#pragma once
#include <memory>
#include <mutex>
#include <optional>

#include "instr/common/log.h"
#include "instr/istate/config_backup.h"
#include "instr/istate/config_service.h"
#include "instr/istate/hq_outbox.h"
#include "instr/istate/northbound.h"
#include "instr/istate/orchestrator.h"
#include <future>

#include "instr/transport/transport.h"
#include "instr/istate/provisioning.h"
#include "instr/istate/device_ops.h"
#include "instr/istate/pst.h"
#include "instr/istate/update_service.h"
#include "instr/platform/platform.h"

namespace instr
{
/// @brief istate: /pst owner, spoke orchestrator and HQ northbound bridge (R4, §7.1).
namespace istate
{

/// @brief istate runtime options.
struct IstateOptions
{
    std::string pst_root;         ///< /pst (or test root).
    std::string run_dir;          ///< /run/instrumentation.
    std::string build_version;    ///< Build version.
    double liveness_hang_timeout_s = 30;       ///< Liveness hang threshold.
    uint64_t spool_max_bytes = 64ull * 1024 * 1024;   ///< Northbound spool budget.
    UpdateFlow::Timing update_timing;             ///< How often a running update is looked at.
    double budget_spool = 64ull * 1024 * 1024;    ///< Spool consumer budget.
    double budget_logs = 128ull * 1024 * 1024;    ///< Logs consumer budget.
    double budget_ota = 512ull * 1024 * 1024;     ///< OTA staging budget.
    double budget_backup = 256ull * 1024 * 1024;  ///< Backup budget.
};

class HqClient; ///< forward (hq_client.h)

/// @brief istate core: owns /pst, orchestration, northbound transport and policy.
class IstateCore
{
  public:
    /// @brief Construct the core over storage, platform, clock, logger and options.
    /// @param opts Runtime options.
    /// @param fs Storage backend.
    /// @param plat Platform.
    /// @param ts Clock.
    /// @param log Logger.
    IstateCore(IstateOptions opts, IFileSystem& fs, platform::IPlatform& plat, TimeSource& ts, Logger& log);

    /// @brief Mount /pst, validate, seed defaults on virgin; provisioning; start the spokes in order.
    ///
    /// Returns false only when the platform is unusable.
    /// @param default_yaml Image default YAML per daemon.
    /// @return True when the platform is usable; false only when unusable.
    bool boot(const std::map<std::string, std::string>& default_yaml);
    /// @brief Graceful shutdown: stop spokes, persist state, write the clean marker.
    void shutdown();

    /// @brief Subsystems (wired into the hub server).
    /// @{
    /// @return The /pst store.
    PstStore& pst()
    {
        return pst_;
    }
    /// @brief Budget manager access.
    /// @return The budget manager.
    BudgetManager& budgets()
    {
        return budgets_;
    }
    /// @brief Provisioner access.
    /// @return The provisioner.
    Provisioner& provisioner()
    {
        return provisioner_;
    }
    /// @brief Orchestrator access.
    /// @return The orchestrator.
    Orchestrator& orchestrator()
    {
        return orchestrator_;
    }
    /// @brief Event timeline access.
    /// @return The event timeline.
    EventTimeline& timeline()
    {
        return timeline_;
    }
    /// @brief Live-tail fanout access.
    /// @return The tail fanout.
    TailFanout& tail_fanout()
    {
        return tail_fanout_;
    }
    /// @brief Northbound spool access.
    /// @return The outbox.
    HqOutbox& outbox()
    {
        return outbox_;
    }
    /// @brief The HQ side of istate.
    /// @return The client, or nullptr while there is none.
    HqClient* hq() const
    {
        return hq_;
    }
    /// @brief How to tell whether HQ can be reached; network changes are judged by it.
    /// @param f Returns true while online; must not call back into the core.
    void set_hq_online_fn(std::function<bool()> f)
    {
        std::lock_guard<std::mutex> lk(relay_mu_);
        hq_online_ = std::move(f);
    }
    /// @brief Register the HQ client; nullptr removes it.
    /// @param hq The client (not owned).
    void set_hq(HqClient* hq)
    {
        hq_ = hq;
    }
    /// @brief Config service access.
    /// @return The config service.
    ConfigService& config_service()
    {
        return config_service_;
    }
    /// @brief Audit log access.
    /// @return The audit log.
    AuditLog& audit()
    {
        return audit_;
    }
    /// @brief Logger access.
    /// @return Logger access.
    Logger& log()
    {
        return log_;
    }
    /// @}
    /// @brief Clock access.
    /// @return Clock access.
    TimeSource& clock()
    {
        return ts_;
    }
    /// @brief Platform access.
    /// @return Platform access.
    platform::IPlatform& platform()
    {
        return plat_;
    }
    /// @brief Runtime options.
    /// @return Runtime options.
    const IstateOptions& options() const
    {
        return opts_;
    }

    /// @brief Time policy (istate owns policy; networkd applies, §R8).
    /// @{
    struct TimePolicyState
    {
        std::vector<std::string> source_priority = {"gnss", "ptp", "ntp"};   ///< Locked preference order.
        std::string current_source = "unsynced";   ///< Source currently in use.
        double offset_ms = 0;         ///< Reported offset.
        double lock_quality = 0;      ///< 0..1 confidence.
        bool locked = false;          ///< Any source disciplined.
    };
    /// @brief Current time policy.
    /// @return A copy of the state.
    TimePolicyState time_policy() const
    {
        std::lock_guard<std::mutex> lk(time_mu_);
        return time_policy_;
    }
    /// @brief Called when a time source acquires lock: re-stamp spooled data (§4).
    /// @param source Lock source name.
    /// @param offset_ns Wall-clock correction in nanoseconds.
    /// @return Number of pending records re-stamped.
    size_t on_time_lock(const std::string& source, int64_t offset_ns);

    /// @brief Northbound ingest from spokes.
    ///
    /// Each spoke's typed frames arrive as GenericSpokeMsg; istate routes them:
    /// telemetry → northbound spool (SPOOL_TELEMETRY), faults → protected,
    /// alarms → protected + timeline, samples → relay to telemetry, logs → tail
    /// fanout + spool refs, ota/backup events → timeline.
    /// @param msg Spoke frame routed by type.
    void on_spoke_msg(const transport::GenericSpokeMsg& msg);

    /// @brief Spoke command relay (Configuration → spoke, §3.3): correlated acks.
    struct PendingRelay
    {
        std::string daemon;                  ///< Spoke it was sent to.
        std::promise<std::string> promise;   ///< Fulfilled by the spoke's ack.
    };
    /// @brief Relay a command to a spoke; resolves when its ack arrives.
    /// @param daemon Spoke to relay to.
    /// @param cmd Command to run.
    /// @param id Receives the relay id for forget_relay(); may be null.
    /// @return Resolves with the ack JSON when the spoke answers, or when its session ends.
    std::future<std::string> relay_command(const std::string& daemon, const common::Command& cmd, uint64_t* id = nullptr);
    /// @brief Stop waiting for a relay.
    /// @param id Relay id from relay_command().
    void forget_relay(uint64_t id);
    /// @brief A spoke's session ended: fail what was waiting for it.
    /// @param daemon Spoke that went away.
    void on_spoke_gone(const std::string& daemon);
    /// @brief Run a spoke command and wait for its answer.
    /// @param daemon Spoke to call.
    /// @param op Command name.
    /// @param args Its arguments.
    /// @param timeout_s Longest wait; 0 = as long as the spoke stays connected.
    /// @param keep_going Polled while waiting; false gives up.
    /// @return The answer's data, or the error.
    Result<JValue> call_spoke(const std::string& daemon, const std::string& op, const JValue& args, int timeout_s, const std::function<bool()>& keep_going = nullptr);
    /// @brief Complete a pending relay with a spoke's ack.
    /// @param daemon Spoke that acked.
    /// @param ack Ack frame.
    void on_spoke_ack(const std::string& daemon, const common::Ack& ack);

    /// @brief Wiring: forward hub messages to a spoke's session (per-daemon sessions register themselves with the core).
    using RelayFn = std::function<bool(const std::string& daemon, const transport::GenericHubMsg&)>;
    /// @brief Install the hub-message relay into spoke sessions.
    /// @param f Relay callback (daemon, message) → bool.
    void set_relay_fn(RelayFn f)
    {
        std::lock_guard<std::mutex> lk(relay_fn_mu_);
        relay_fn_ = std::make_shared<const RelayFn>(std::move(f));
    }
    /// @brief Image default YAML provider (used for seeding + system reset).
    /// @param f Image defaults provider.
    void set_default_provider(std::function<std::map<std::string, std::string>()> f)
    {
        default_provider_ = std::move(f);
    }

    /// @brief A spoke completed (or failed) the registration handshake (§3.1).
    ///
    /// The orchestrator records build version, proto version and capabilities,
    /// and a mismatch raises an alarm — refusing quietly would leave a
    /// partially updated fleet looking healthy.
    /// @param req Registration request.
    /// @param accepted Whether the handshake was accepted.
    void on_spoke_registration(const common::RegistrationRequest& req, bool accepted);

    /// @brief Alarms istate declares (R5, §6, §11).
    ///
    /// R5: alarms are declared, never inferred — only an application sets one.
    /// istate is the application that owns storage budgets, /pst integrity, the
    /// registration handshake and the clock, so these are its to declare. It
    /// does so by asking the Alarms daemon through the same relay everything
    /// else uses (R1); it never writes the alarm table itself.
    /// @{
    /// @param alarm_id Packed alarm identity.
    /// @param text Additional text.
    void raise_alarm(uint32_t alarm_id, const std::string& text);
    /// @brief Clear an istate-declared alarm through the Alarms relay.
    /// @param alarm_id Packed alarm identity.
    void clear_alarm(uint32_t alarm_id);
    /// @}

    /// @brief Capability manifest (§5.1), loaded from the board's descriptor.
    ///
    /// istate must report what this board actually has: a hardcoded list claims
    /// GNSS and CAN on every target and turns "honest reporting" into "fails
    /// the call later".
    /// @param caps Board capability manifest.
    void set_capabilities(std::vector<std::string> caps)
    {
        capabilities_ = std::move(caps);
    }
    /// @brief Reported capabilities.
    /// @return Reported capabilities.
    const std::vector<std::string>& capabilities() const
    {
        return capabilities_;
    }

    /// @brief Configuration delivery to spokes (R4, §7, §9).
    ///
    /// istate is the sole reader of /pst: a spoke asks on registration and is
    /// pushed a new delivery whenever its config changes.
    /// @{
    /// @brief Push a daemon's config; false when it has no open session (it will ask again on reconnect).
    /// @param daemon Daemon to push to.
    /// @return False when the spoke has no open session.
    bool deliver_config(const std::string& daemon);
    /// @brief A stored config changed: push it, or leave it to tick_changes() when it waits for a confirmation.
    /// @param daemon Daemon whose config changed.
    void config_changed(const std::string& daemon);
    /// @brief Keep a change that waits for its confirmation.
    /// @param change_id Id from SetConfig.
    /// @param actor Who confirms (audit).
    /// @return ok(), or why it cannot be confirmed.
    Error confirm_change(const std::string& change_id, const std::string& actor);
    /// @brief Undo a change that waits for its confirmation, now.
    /// @param change_id Id from SetConfig.
    /// @param actor Who undoes it (audit).
    /// @return ok(), or why it cannot be undone.
    Error revert_change(const std::string& change_id, const std::string& actor);
    /// @brief Periodic work: send a waiting change, or undo it when its time is over.
    void tick_changes();
    /// @brief Push the current config to every spoke with an open session.
    void deliver_config_all();
    /// @brief Revision of the config last delivered to a daemon (0 = never).
    /// @param daemon Daemon to query.
    /// @return The last delivered revision (0 = never).
    uint64_t config_revision(const std::string& daemon) const;
    /// @brief Last delivery outcome reported by a spoke (§9: a rejected push is loud).
    struct ConfigAckState
    {
        uint64_t revision = 0;       ///< Revision the ack refers to.
        bool applied = false;        ///< Whether the spoke accepted it.
        std::string reason;          ///< Rejection reason when not applied.
    };
    /// @brief Ack state for a daemon.
    /// @param daemon Daemon to query.
    /// @return The last ack state for the daemon.
    ConfigAckState config_ack_state(const std::string& daemon) const;
    /// @brief How far the stored document of a daemon has got.
    struct ConfigProgress
    {
        std::string state;               ///< applying, applied, failed, waiting; empty when no daemon receives it.
        std::string error;               ///< Why it failed.
        ConfigService::Trial trial;      ///< Network change on trial, for networkd.
    };
    /// @brief Progress of a daemon's document.
    /// @param daemon Daemon to query.
    ConfigProgress config_progress(const std::string& daemon) const;
    /// @}

    /// @brief System info for the Configuration API.
    /// @return The system info as JSON.
    std::string system_info_json() const;
    /// @brief Budget usage report.
    /// @return The budget usage report as JSON.
    std::string budgets_json() const;

    /// @brief istate's half of backup and restore (§7.10).
    /// @return The configuration backup.
    ConfigBackup& config_backup()
    {
        return config_backup_;
    }
    /// @brief The configuration of every daemon at one moment, for a backup.
    /// @return The files, or an error.
    Result<ConfigBackup::Files> config_snapshot() const
    {
        return config_service_.exclusive([this] { return config_backup_.snapshot(); });
    }
    /// @brief Store documents from HQ, all or none, and hand them to their daemons.
    /// @param documents YAML by daemon.
    /// @return What happened.
    ConfigService::PushResult push_config(const std::map<std::string, std::string>& documents);
    /// @brief Restore a checked configuration and push it to every daemon.
    /// @param archive Configuration files, of this or another release.
    /// @param schema_version Schema version they were written under.
    /// @param actor Who asked.
    /// @return ok(), or why nothing was changed.
    Error restore_config(const ConfigBackup::Files& archive, const std::string& schema_version, const std::string& actor);

    /// @brief OS updates, relayed to the ota spoke (§7.9).
    /// @return The update service.
    UpdateService& updates()
    {
        return updates_;
    }

    /// @brief What HQ may have done to this device.
    /// @return The device operations.
    DeviceOps& ops()
    {
        return ops_;
    }
    /// @brief Storage backend.
    /// @return The storage backend.
    IFileSystem& filesystem()
    {
        return fs_;
    }

    /// @brief System reset (§6.1, §3.3 Configuration API).
    ///
    /// Puts every setting back to the image defaults and clears what the
    /// daemons have stored; the pairing with HQ, web accounts and backups stay.
    /// @param actor Who requested the reset (audit).
    /// @return True once ordered: it happens during the restart that follows. Busy during an update.
    Result<bool> system_reset(const std::string& actor);
    /// @brief Factory reset (manufacturing operation, explicitly gated).
    /// @param actor Who requested the reset (audit).
    /// @param confirmation Required confirmation string.
    /// @return True when performed, or an error.
    Result<bool> factory_reset(const std::string& actor, const std::string& confirmation);

    /// @brief Unclean-shutdown detection (§11).
    ///
    /// The clean-shutdown marker lives under /pst/state (persistent — /run is
    /// tmpfs and would look unclean every boot). boot() observes the previous
    /// run's marker, reports an unclean shutdown northbound, then clears it;
    /// shutdown() writes it again.
    void write_clean_shutdown_marker();
    /// @brief Marker file path.
    /// @return The marker file path.
    std::string clean_shutdown_marker_path() const;
    /// @brief Path of the mark that istate has run on this /pst.
    std::string running_marker_path() const;
    /// @brief True when the previous shutdown was clean.
    bool last_shutdown_clean() const
    {
        return observed_clean_shutdown_;
    }

  private:
    /// @brief Send a message to a spoke.
    /// @param daemon Spoke to send to.
    /// @param m The message.
    /// @return False when it has no open session, or the servers do not run yet.
    bool relay(const std::string& daemon, const transport::GenericHubMsg& m);
    /// @brief Report what became of a change, and push the previous config when it was undone.
    void change_event(const ConfigService::ChangeEvent& ev);
    /// @brief Send an alarm change to the Alarms daemon. Call with alarm_mu_ held.
    /// @param alarm_id Packed alarm identity.
    /// @param text Text to raise it with; none clears it.
    /// @return False when the daemon is not connected.
    bool send_alarm(uint32_t alarm_id, const std::optional<std::string>& text);
    /// @brief Send an alarm change, or hold it until the Alarms daemon registers.
    void change_alarm(uint32_t alarm_id, std::optional<std::string> text);
    /// @brief Merge this release's defaults when they are not the ones merged last.
    /// @param default_yaml Image default YAML per daemon.
    void migrate_config(const std::map<std::string, std::string>& default_yaml);

    IstateOptions opts_;              ///< Runtime options.
    IFileSystem& fs_;                  ///< Storage backend.
    platform::IPlatform& plat_;        ///< Platform (not owned).
    TimeSource& ts_;                   ///< Clock (not owned).
    Logger& log_;                      ///< Logger (not owned).

    BudgetManager budgets_;            ///< Per-consumer budgets.
    PstStore pst_;                     ///< /pst store.
    ConfigBackup config_backup_{pst_, fs_};   ///< Backup and restore of the configuration.
    Provisioner provisioner_;          ///< First-boot provisioning.
    Orchestrator orchestrator_;        ///< Spoke lifecycle.
    EventTimeline timeline_;           ///< Ordered event stream.
    TailFanout tail_fanout_;           ///< Live tail subscribers.
    HqOutbox outbox_;                  ///< Queue toward HQ.
    std::atomic<HqClient*> hq_{nullptr};   ///< HQ side; set by its constructor.
    std::function<bool()> hq_online_;  ///< Guarded by relay_mu_.
    ConfigService config_service_;     ///< Config get/set/verify.
    AuditLog audit_;                   ///< Audit trail.
    mutable std::mutex time_mu_;       ///< Guards reconciler_ and time_policy_.
    TimeReconciler reconciler_;        ///< Wall-clock reconciliation.
    TimePolicyState time_policy_;      ///< Current time policy.

    std::string undone_at_start_;      ///< Change that was pending when power was lost.
    std::mutex deliver_mu_;            ///< One delivery at a time: the last one sent holds the newest document.
    mutable std::mutex config_mu_;     ///< Guards config_revisions_/config_acks_.
    std::map<std::string, uint64_t> config_revisions_;    ///< Delivered revision per daemon.
    std::map<std::string, bool> config_sent_;             ///< Whether that revision got out.
    std::map<std::string, ConfigAckState> config_acks_;   ///< Last ack per daemon.

    std::map<uint64_t, std::shared_ptr<PendingRelay>> pending_relays_;   ///< In-flight command relays.
    std::mutex relay_mu_;              ///< Guards pending_relays_.
    uint64_t next_relay_id_ = 1;       ///< Relay id generator.
    std::vector<std::string> capabilities_;       ///< Board capability manifest.
    std::mutex alarm_mu_;              ///< Guards held_alarms_, and keeps raise and clear in order.
    std::map<uint32_t, std::optional<std::string>> held_alarms_;   ///< What the Alarms daemon missed: the text to raise with, or none to clear.
    std::atomic<bool> observed_clean_shutdown_{false};   ///< Result of the marker check at boot.
    std::atomic<uint32_t> boot_count_{1}; ///< Read once at boot(): it cannot change after that.
    std::mutex relay_fn_mu_;           ///< Guards relay_fn_: the servers install it when spokes may already be connected.
    std::shared_ptr<const RelayFn> relay_fn_;   ///< Hub-message relay into spoke sessions.
    std::function<std::map<std::string, std::string>()> default_provider_;   ///< Image defaults provider.
    std::atomic<bool> closing_{false};   ///< shutdown() began: spoke calls end at once.
    UpdateService updates_{*this};     ///< OS updates.
    DeviceOps ops_{*this};             ///< HQ's device operations; last, its thread uses the rest.
};

} // namespace istate
} // namespace instr