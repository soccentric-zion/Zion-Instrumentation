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
 * @file daemons/istate/include/instr/istate/pst.h
 * @brief /pst persistent store (REQ §6, R4). istate is the sole writer
 *
 * Layout: factory/ (read-only after manufacture), system/ (config per
 * daemon, .checksum per folder, redundant copies), state/ (runtime,
 * not backed up), backup/ (local archives). Storage headroom reserved with
 * hard per-consumer budgets enforced and alarms raised before the limit.
 *
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#pragma once
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "instr/common/atomic_file.h"
#include "instr/common/config.h"
#include "instr/common/filesystem.h"

namespace instr
{
/// @brief istate: /pst owner, spoke orchestrator and HQ northbound bridge (R4, §7.1).
namespace istate
{

/// @brief The configuration schema version this build expects in /pst.
///
/// Changed defaults need no new version, see defaults_fingerprint().
inline constexpr const char* kConfigSchemaVersion = "1";

/// @brief Remove settings that earlier releases had and this one does not.
///
/// Schemas refuse unknown keys, so a configuration stored or backed up by an
/// earlier release would otherwise not load any more.
/// @param daemon Daemon the document belongs to.
/// @param doc Document to clean.
void drop_retired_settings(const std::string& daemon, ConfigDocument* doc);

/// @brief What tells the defaults of two releases apart.
/// @param defaults Release default YAML per daemon.
/// @return A hash.
std::string defaults_fingerprint(const std::map<std::string, std::string>& defaults);

/// @brief Read a stored document together with who set its values.
///
/// Without a sidecar the origins are unknown, with one exception: up to image
/// 12 the defaults were stored as shipped and without one. Such a text still has
/// the comment it was shipped with; the first edit removes that.
/// @param yaml The document.
/// @param origins Its sidecar; null when there is none.
/// @param source Name used in errors.
/// @return The document.
Result<ConfigDocument> read_document(const std::string& yaml, const std::string* origins, const std::string& source);

/// @brief Is this a name a daemon can have? It becomes part of a path in /pst.
/// @param name Name from a request.
/// @return True for 1 to 32 lower-case letters.
bool daemon_name(const std::string& name);

/// @brief Order for instr-factory-reset.service, relative to /pst.
inline constexpr const char* kFactoryResetMarker = "system/.factory-reset";
/// @brief Order for a system reset, for the same unit; holds who asked.
inline constexpr const char* kSystemResetMarker = "system/.system-reset";
/// @brief What the unit turns the order into once everything is cleared.
inline constexpr const char* kSystemResetDone = "system/.system-reset-done";

/// @brief Per-consumer storage budgets (§6: spool, logs, OTA staging can never fill the partition and wedge the device).
/// @param consumer Consumer recording usage.
/// @param bytes Current usage in bytes.
class BudgetManager
{
  public:
    /// @brief One consumer's budget.
    struct Budget
    {
        std::string consumer;        ///< spool / logs / ota / backup.
        uint64_t limit_bytes = 0;    ///< Hard cap.
        double alarm_at_pct = 0.8;   ///< Alarm before the limit.
    };
    /// @brief Bind the manager to storage and the /pst root.
    /// @return All configured budgets.
    /// @param fs Storage backend.
    /// @param root /pst root.
    explicit BudgetManager(IFileSystem& fs, const std::string& root) : fs_(fs), root_(root)
    {
    }

    /// @brief Set (or replace) a consumer's budget.
    /// @param consumer Consumer to configure (spool/logs/ota/backup).
    /// @param limit_bytes Hard cap in bytes.
    void set_budget(const std::string& consumer, uint64_t limit_bytes)
    {
        std::lock_guard<std::mutex> lk(mu_);
        budgets_[consumer] = Budget{consumer, limit_bytes};
    }
    /// @brief Reserve bytes for a consumer; fails loudly when over budget.
    /// @param consumer Consumer reserving space.
    /// @param bytes Bytes to reserve.
    /// @return True when allowed, or an error when over budget.
    Result<bool> reserve(const std::string& consumer, uint64_t bytes);
    /// @brief Record a consumer's current usage (registered by the components themselves).
    /// @param consumer Consumer recording usage.
    /// @param bytes Current usage in bytes.
    void record_usage(const std::string& consumer, uint64_t bytes)
    {
        std::lock_guard<std::mutex> lk(mu_);
        usage_[consumer] = bytes;
    }
    /// @brief A consumer's recorded usage (0 when unregistered).
    /// @param consumer Consumer to query.
    /// @return Recorded usage in bytes (0 when unregistered).
    uint64_t usage(const std::string& consumer) const
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = usage_.find(consumer);
        return it == usage_.end() ? 0 : it->second;
    }
    /// @brief Consumers over their 80% warning line (alarm before the limit).
    /// @param fs Storage backend.
    /// @param root /pst root.
    /// @param budgets Budget enforcement (not owned).
    /// @return Consumers over their 80% warning line.
    std::vector<std::string> over_warning() const;
    /// @brief Consumers over their hard limit.
    /// @return Consumers over their hard limit.
    std::vector<std::string> over_limit() const;
    /// @brief All configured budgets.
    /// @return All configured budgets.
    std::map<std::string, Budget> budgets() const
    {
        std::lock_guard<std::mutex> lk(mu_);
        return budgets_;
    }

  private:
    mutable std::mutex mu_;                   ///< Guards the maps: spokes report usage from their own threads.
    IFileSystem& fs_;                        ///< Storage backend.
    std::string root_;                       ///< /pst root.
    std::map<std::string, Budget> budgets_;   ///< Configured budgets.
    std::map<std::string, uint64_t> usage_;   ///< Recorded usage per consumer.
};

/// @brief The /pst store: sole reader and writer of device-persistent state (R4).
class PstStore
{
  public:
    /// @brief Bind the store to a filesystem, root and budget manager.
    /// @param fs Storage backend.
    /// @param root /pst root.
    /// @param budgets Budget enforcement (not owned).
    PstStore(IFileSystem& fs, const std::string& root, BudgetManager& budgets) : fs_(fs), root_(root), budgets_(budgets)
    {
    }

    /// @brief Mount-and-validate report.
    struct MountReport
    {
        bool ok = false;                            ///< Store usable.
        bool virgin = true;                         ///< No system/ yet.
        std::vector<std::string> recovered_from_backup;   ///< Files restored from .bak copies.
        std::vector<std::string> corrupt;            ///< Unrecoverable files.
    };
    /// @brief Mount and validate: verify checksums with fallback to redundant copies (REQ §11).
    /// @return The mount-and-validate report.
    MountReport mount();
    /// @brief Seed system/ from the shipped default YAML set (first boot / system reset).
    /// @param daemon_default_yaml Image default YAML per daemon.
    /// @return ok(), or the write error.
    Error seed_defaults(const std::map<std::string, std::string>& daemon_default_yaml);

    /// @brief Load a daemon's configuration (sole reader).
    /// @param new_defaults Release default YAML per daemon.
    /// @param daemon Daemon whose config to read.
    /// @return The added paths.
    Result<ConfigDocument> load_config(const std::string& daemon) const;
    /// @brief The same document from memory: what a caller that only looks should use.
    ///
    /// It never waits for a write. A change shows once it is on disk. Only a
    /// document that could not be read so far is looked for on disk.
    /// @param daemon Daemon whose config to read.
    /// @return The config document, or an error.
    Result<ConfigDocument> config(const std::string& daemon) const;
    /// @brief While one exists, changed documents stay out of config(); then all show at once.
    ///
    /// Documents are written by one thread at a time (ConfigService sees to it).
    class Batch
    {
      public:
        /// @param pst Store that is about to be written.
        explicit Batch(PstStore& pst);
        ~Batch();
        Batch(const Batch&) = delete;
        Batch& operator=(const Batch&) = delete;

      private:
        PstStore& pst_;   ///< The store.
    };
    /// @brief Persist a daemon's configuration atomically with checksum+backup.
    /// @param daemon Daemon whose config to write.
    /// @param doc Document to persist.
    /// @return ok(), or the write error.
    Error save_config(const std::string& daemon, const ConfigDocument& doc);
    /// @brief Read a checksum-protected file with fallback to its .bak copy.
    /// @param rel_path Protected file to read.
    /// @return Verified contents (with .bak fallback), or an error.
    Result<std::string> read_protected(const std::string& rel_path) const;
    /// @brief Write a checksum-protected file atomically.
    /// @param rel_path Protected file to write.
    /// @param data Complete contents to write.
    /// @return ok(), or the write error.
    Error write_protected(const std::string& rel_path, const std::string& data);
    /// @brief Remove a protected file with its checksum and its copy.
    /// @param rel_path Protected file to remove; it may be missing.
    /// @return ok(), or the storage error.
    Error remove_protected(const std::string& rel_path);

    /// @brief Test whether a path exists under the root.
    /// @param rel_path Path to test under the root.
    /// @return True when it exists.
    bool exists(const std::string& rel_path) const
    {
        return fs_.exists(fs_.join(root_, rel_path));
    }

    /// @brief Current schema version (§6: .schema-version drives migration). Read from disk once.
    /// @return The schema version recorded on disk.
    std::string schema_version() const;
    /// @brief Record a new schema version.
    /// @param v Schema version to record.
    /// @return ok(), or the write error.
    Error set_schema_version(const std::string& v);
    /// @brief Fingerprint of the defaults that were last merged completely.
    /// @return The fingerprint; empty when none is recorded (up to image 12).
    std::string merged_defaults() const;
    /// @brief Record it. Only after the documents: until then the merge is repeated.
    /// @param fingerprint See defaults_fingerprint().
    /// @return ok(), or the write error.
    Error set_merged_defaults(const std::string& fingerprint);

    /// @brief Order a system reset (§6.1). It happens at the next boot, like a factory reset.
    ///
    /// Clears system/ and state/. Keeps factory/, backup/, the web accounts and
    /// the pairing with HQ: a reset must not cut the device off.
    /// @param actor Who asked.
    /// @return ok() once the order is stored.
    Error order_system_reset(const std::string& actor);
    /// @brief True while an ordered system reset has not happened.
    bool system_reset_ordered() const;
    /// @brief Who asked for the system reset that has just happened.
    /// @return The actor, or NotFound when there was none since forget_system_reset().
    Result<std::string> system_reset_done() const;
    /// @brief The reset has been reported.
    void forget_system_reset();
    /// @brief Order a factory reset (§6.1). It happens at the next boot.
    ///
    /// Most of /pst belongs to other users, the web accounts among them, so a
    /// root unit does it (instr-factory-reset.service), before anything runs.
    /// @return ok() once the order is stored.
    Error order_factory_reset();
    /// @brief True while an ordered factory reset has not happened.
    bool factory_reset_ordered() const;

    /// @brief Absolute path of a relative path under the root.
    /// @param rel Path relative to the root.
    /// @return The absolute path under the root.
    std::string path(const std::string& rel) const
    {
        return fs_.join(root_, rel);
    }

  private:
    void changing(const std::string& rel_path);
    void publish();

    IFileSystem& fs_;            ///< Storage backend.
    std::string root_;           ///< /pst root.
    BudgetManager& budgets_;     ///< Budget enforcement (not owned).

    mutable std::mutex mem_mu_;                          ///< Guards everything below; never held during a file operation.
    mutable std::map<std::string, ConfigDocument> docs_; ///< Documents as stored.
    mutable std::string schema_version_;                 ///< As stored; empty = not read yet.
    std::set<std::string> dirty_;                        ///< Daemons whose document is being written.
    int batches_ = 0;                                    ///< Open batches.
    uint64_t writes_ = 0;                                ///< Changes with every write, so that an older read is not kept.
};

} // namespace istate
} // namespace instr