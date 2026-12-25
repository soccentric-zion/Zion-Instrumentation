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
 * @file daemons/networkd/include/instr/networkd/daemon.h
 * @brief networkd daemon facade: core state, command table + spoke channel
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#pragma once
#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

#include "instr/common/command_table.h"
#include "instr/common/config_sink.h"
#include "instr/common/periodic.h"
#include "instr/networkd/applier.h"
#include "instr/networkd/domain.h"
#include "instr/platform/platform.h"
#include "instr/transport/transport.h"
#include "networkd.grpc.pb.h"

namespace instr
{
/// @brief networkd: network settings, firewall and remote access (§7.2).
namespace networkd
{
using namespace domain;
using namespace instr::transport;

/// @brief networkd core: the document in force, SSH windows, link state and events.
class NetworkdCore
{
  public:
    /// @brief Bind the core to the platform, a clock and what applies settings.
    /// @param plat Source of live interface state.
    /// @param ts Clock.
    /// @param applier Puts settings into force; nullptr records them only.
    NetworkdCore(platform::IPlatform& plat, TimeSource& ts, IApplier* applier = nullptr) : plat_(plat), ts_(ts), applier_(applier ? applier : &recorder_)
    {
    }

    /// @brief Settings of the daemon itself.
    struct Config
    {
        bool enabled = true;                        ///< Master switch.
        uint32_t remote_ssh_max_ttl_s = 8 * 3600;   ///< Window cap.
        double connectivity_probe_interval_s = 10.0;   ///< Probe cadence.
        double ssh_sweep_interval_s = 30.0;         ///< Window expiry sweep cadence.
    };
    /// @brief Current configuration.
    /// @return Current configuration.
    Config config() const;
    /// @brief Check and apply the document delivered by istate.
    /// @param doc Parsed, schema-validated document.
    /// @return ok(), or every problem found while checking or applying.
    Error apply_config(const ConfigDocument& doc);
    /// @brief Install a callback fired when a new config is accepted.
    /// @param f Config-accepted listener.
    void set_config_listener(std::function<void(const Config&)> f)
    {
        std::lock_guard<std::mutex> lk(mu_);
        on_config_ = std::move(f);
    }

    /// @brief Apply the current document again.
    /// @return ok(), or what went wrong.
    Error apply();
    /// @brief Add a firewall rule until the next delivery.
    /// @param rule Rule in the shape of the document.
    /// @return ok(), or why it was refused.
    Error add_runtime_rule(const JValue& rule);

    /// @brief Open a time-boxed SSH window.
    /// @param operator_name Who asked for it.
    /// @param ttl_s Requested lifetime.
    /// @return The window, or why it could not be opened.
    Result<SshWindow> open_ssh(const std::string& operator_name, uint64_t ttl_s);
    /// @brief Close every SSH window.
    /// @return ok(), or what went wrong.
    Error close_ssh();
    /// @brief Open SSH windows.
    std::vector<SshWindow> ssh_windows() const;

    /// @brief Periodic work (§7.2): expire SSH windows. Returns events to emit upward.
    /// @return Events to emit upward.
    std::vector<std::pair<std::string, std::string>> sweep_remote_access();
    /// @brief Periodic work (§7.2): report links that came up or went down and re-rank interfaces.
    /// @return Events to emit upward.
    std::vector<std::pair<std::string, std::string>> probe_connectivity();

    /// @brief The document in force.
    /// @return A copy.
    settings::Settings current() const;
    /// @brief Render effective state as JSON (ctrl "status"). Holds no secret.
    /// @return The effective state as JSON.
    std::string status_json() const;
    /// @brief Interfaces of the document, best uplink first.
    /// @return Names.
    std::vector<std::string> ranking() const;

    /// @brief Wall seconds (best-effort when the clock is unlocked: monotonic fallback).
    int64_t wall_now_s() const
    {
        int64_t w = ts_.wall_ns() / 1'000'000'000ll;
        return w > 1'500'000'000ll ? w : int64_t(1'700'000'000ll);
    }

    /// @brief Events emitted upward to istate (kind, detail).
    /// @param f Event sink (kind, detail).
    void set_event_sink(std::function<void(const std::string& kind, const std::string& detail)> f)
    {
        std::lock_guard<std::mutex> lk(mu_);
        event_sink_ = std::move(f);
    }

  private:
    /// @brief Apply @p s and remember the outcome; mu_ is held.
    Error apply_locked(const settings::Settings& s);
    void emit(const std::vector<std::pair<std::string, std::string>>& events);

    platform::IPlatform& plat_;         ///< Live interface state (not owned).
    TimeSource& ts_;                    ///< Clock (not owned).
    RecordingApplier recorder_;         ///< Used when no applier is given.
    IApplier* applier_;                 ///< Puts settings into force (not owned).
    mutable std::mutex mu_;             ///< Guards everything below: channel, ctrl and timer threads call in.
    Config cfg_;                        ///< Current configuration.
    settings::Settings settings_;       ///< Document in force.
    bool configured_ = false;           ///< A document has been applied.
    RemoteAccessManager ssh_;           ///< Remote-access windows.
    std::string last_error_;            ///< Problems of the last apply.
    int64_t last_apply_s_ = 0;          ///< Wall time of the last apply.
    std::map<std::string, bool> links_; ///< Last seen carrier per interface.
    std::vector<std::string> last_rank_;       ///< Last computed interface ranking.
    std::function<void(const Config&)> on_config_;   ///< Config-accepted listener.
    std::function<void(const std::string&, const std::string&)> event_sink_;   ///< Event sink.
};

/// @brief Build the networkd ctrl command table (status, firewall, ssh).
/// @param core Domain core the table reads from.
/// @return The command table.
CommandTable build_networkd_table(NetworkdCore* core);

/// @brief Spoke runner (same shape for all spokes; typed to networkd frames).
class NetworkdSpoke
{
  public:
    /// @brief Wire the channel, config sink and handlers together.
    /// @param core Domain core.
    /// @param log Logger.
    /// @param table Command table.
    /// @param hub_target istate gRPC target.
    /// @param build_version Build version to advertise.
    NetworkdSpoke(NetworkdCore* core, Logger* log, const CommandTable* table, const std::string& hub_target, const std::string& build_version);
    /// @brief Start the channel.
    void start();
    /// @brief Stop the channel.
    void stop();
    /// @brief True while registered with istate.
    bool registered() const
    {
        return channel_->registered();
    }
    /// @brief Install the schema every config delivery must satisfy (R4, §9).
    /// @param schema Schema every config delivery must satisfy.
    void set_schema(JValue schema);
    /// @brief Revision of the last config applied.
    uint64_t config_revision() const
    {
        return channel_->config_revision();
    }
    /// @brief Queue a network event to istate.
    /// @param ev Network event to queue.
    void send_event(const networkd::NetworkEvent& ev);

  private:
    NetworkdCore* core_;                      ///< Domain core (not owned).
    Logger* log_;                             ///< Logger (not owned).
    const CommandTable* table_;               ///< Command table (not owned).
    std::unique_ptr<ConfigSink> config_sink_;      ///< Validates and applies config deliveries.
    std::unique_ptr<SpokeChannel<networkd::NetworkHub, networkd::NetworkSpokeFrame, networkd::NetworkHubFrame>> channel_;   ///< gRPC channel to istate.
};

} // namespace networkd
} // namespace instr
