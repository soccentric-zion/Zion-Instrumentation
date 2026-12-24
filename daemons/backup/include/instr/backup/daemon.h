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
 * @file daemons/backup/include/instr/backup/daemon.h
 * @brief backup daemon facade: core + command table + spoke
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#pragma once
#include <functional>
#include <memory>
#include <mutex>
#include <string>

#include "instr/backup/domain.h"
#include "instr/common/command_table.h"
#include "instr/common/config_sink.h"
#include "instr/common/periodic.h"
#include "instr/transport/transport.h"
#include "backup.grpc.pb.h"

namespace instr
{
/// @brief Backup daemon: encrypted archives, restore and reset (§7.10).
namespace backup
{
using namespace domain;
using namespace instr::transport;

/// @brief Backup core: configuration, and the two calls only istate can answer.
///
/// This daemon cannot read /pst/system and does not write it: istate hands out
/// the configuration and puts a checked one back (R4).
class BackupCore
{
  public:
    /// @brief Gets the current configuration and the archive key.
    using SnapshotFn = std::function<Result<Snapshot>()>;
    /// @brief Puts a checked configuration in place, completely or not at all.
    using CommitFn = std::function<Error(const OpenArchive&)>;

    /// @brief Bind the core.
    /// @param fs Storage backend.
    /// @param dir Archive directory.
    /// @param ts Clock.
    BackupCore(IFileSystem& fs, const std::string& dir, TimeSource& ts) : engine_(fs, dir), ts_(ts)
    {
    }

    /// @brief Configuration delivered by istate (§7.10, §9).
    struct Config
    {
        bool enabled = true;                  ///< false: no scheduled backups.
        bool schedule_enabled = false;        ///< Periodic backups on/off.
        double schedule_interval_s = 86400;   ///< Age of the newest archive that makes another due.
        uint32_t retain_archives = 5;         ///< Retention count.
    };
    /// @brief Apply an istate-delivered config document (validates values).
    /// @param doc Parsed, schema-validated document.
    /// @return ok(), or an error describing why the values were refused.
    Error apply_config(const ConfigDocument& doc);
    /// @brief Current configuration.
    Config config() const;
    /// @brief Change the schedule until the next delivery.
    /// @param enabled True to enable periodic backups.
    /// @param interval_s Cadence in seconds.
    /// @return ok(), or InvalidArgument below a minute.
    Error set_schedule(bool enabled, double interval_s);

    /// @brief Install the calls to istate.
    /// @param snapshot Gets the configuration.
    /// @param commit Puts one back.
    void set_istate(SnapshotFn snapshot, CommitFn commit);
    /// @brief Install the event sink (backup/restore results).
    /// @param f Receives action, archive, outcome and error text.
    void set_event_sink(std::function<void(const std::string& action, const std::string& archive, bool ok, const std::string& err)> f);

    /// @brief Back up now.
    /// @param reason Event kind: "create" or "scheduled".
    /// @return The new archive.
    Result<ArchiveInfo> create(const std::string& reason);
    /// @brief Back up if the schedule says one is due. Call now and then.
    void run_schedule();
    /// @brief Check an archive completely.
    /// @param name Stored archive.
    /// @param current Receives the current configuration; may be null.
    /// @return Its contents.
    Result<OpenArchive> check(const std::string& name, FileSet* current = nullptr);
    /// @brief Restore: check everything, then let istate commit it.
    /// @param blob Archive bytes.
    /// @param name Name for events.
    /// @return Number of files in the archive.
    Result<size_t> restore(const std::string& blob, const std::string& name);
    /// @brief The archives.
    BackupEngine& engine()
    {
        return engine_;
    }

  private:
    Result<Snapshot> snapshot();
    void emit(const std::string& action, const std::string& archive, const Error& e);

    BackupEngine engine_;     ///< Archive engine.
    TimeSource& ts_;          ///< Clock (not owned).
    mutable std::mutex mu_;   ///< Guards cfg_ and the hooks.
    Config cfg_;              ///< Current configuration.
    SnapshotFn snapshot_;     ///< istate's configuration.
    CommitFn commit_;         ///< istate's commit.
    std::function<void(const std::string&, const std::string&, bool, const std::string&)> sink_;   ///< Event sink.
    std::mutex work_mu_;      ///< One backup or restore at a time.
};

/// @brief Build the backup ctrl command table (create, list, verify, restore).
/// @param core Domain core the table reads from.
/// @return The command table.
CommandTable build_backup_table(BackupCore* core);

/// @brief Spoke: transport to istate plus the schema-validated config sink.
class BackupSpoke
{
  public:
    /// @brief Wire the channel, config sink and handlers together.
    /// @param core Domain core.
    /// @param log Logger.
    /// @param table Command table.
    /// @param hub_target istate gRPC target.
    /// @param build_version Build version to advertise.
    BackupSpoke(BackupCore* core, Logger* log, const CommandTable* table, const std::string& hub_target, const std::string& build_version);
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
    /// @brief Queue a backup event to istate.
    /// @param action Event kind.
    /// @param archive Archive name.
    /// @param meta Detail.
    /// @param ok Outcome.
    /// @param err Error text when failed.
    void send_event(const std::string& action, const std::string& archive, const std::string& meta, bool ok, const std::string& err);

  private:
    std::unique_ptr<backup::BackupHub::Stub> hub_;   ///< For the calls to istate, beside the channel.
    BackupCore* core_;                        ///< Domain core (not owned).
    Logger* log_;                             ///< Logger (not owned).
    const CommandTable* table_;               ///< Command table (not owned).
    std::unique_ptr<ConfigSink> config_sink_;      ///< Validates and applies config deliveries.
    std::unique_ptr<SpokeChannel<backup::BackupHub, backup::BackupSpokeFrame, backup::BackupHubFrame>> channel_;   ///< gRPC channel to istate.
};

} // namespace backup
} // namespace instr