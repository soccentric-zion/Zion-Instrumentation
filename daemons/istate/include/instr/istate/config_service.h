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
 * @file daemons/istate/include/instr/istate/config_service.h
 * @brief configuration service (REQ §9, §10). Every key carries an
 *
 * origin; HQ pushes are signed and verified on device (whoever
 * controls the connection must not reconfigure a fleet); audit trail records who changed
 * what, when, from where; drift report exposes effective config.
 *
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#pragma once
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <mutex>
#include <string>
#include <vector>

#include "instr/common/config.h"
#include "instr/common/crypto.h"
#include "instr/common/filesystem.h"
#include "instr/istate/pst.h"
#include "instr/common/timestamps.h"

namespace instr
{
/// @brief istate: /pst owner, spoke orchestrator and HQ northbound bridge (R4, §7.1).
namespace istate
{

/// @brief One auditable action, appended to the tamper-evident log.
struct AuditEntry
{
    uint64_t seq = 0;             ///< Monotonic entry sequence.
    int64_t wall_unix_s = 0;      ///< Wall time of the action.
    std::string actor;            ///< Who (local operator / hq / app).
    std::string source;           ///< From where (configuration-ui / hq / local-console).
    std::string action;           ///< config_set / update / remote_access / reset.
    std::string detail_json;      ///< Action detail.
};

/// @brief Bounded, persisted audit log of configuration-changing actions.
class AuditLog
{
  public:
    /// @brief Bind the log to storage, a path and a size bound.
    /// @param fs Storage backend.
    /// @param path Audit file path.
    /// @param max_entries Entry bound (oldest dropped).
    AuditLog(IFileSystem& fs, const std::string& path, size_t max_entries) : fs_(fs), path_(path), max_entries_(max_entries)
    {
    }
    /// @brief Append one entry (stamped from @p ts).
    /// @param actor Who performed the action.
    /// @param source Where it came from.
    /// @param action Action kind.
    /// @param detail_json Action detail.
    /// @param ts Clock for stamping.
    void append(const std::string& actor, const std::string& source, const std::string& action, const std::string& detail_json, TimeSource& ts);
    /// @brief In-memory entries, oldest first.
    /// @return In-memory entries, oldest first.
    std::deque<AuditEntry> entries() const
    {
        std::lock_guard<std::mutex> lk(mu_);
        return entries_;
    }
    /// @brief Persist the log atomically.
    /// @return ok(), or the write error.
    Error persist();
    /// @brief Load the log (tolerates a missing file).
    /// @return ok(), or the load error.
    Error load();

  private:
    IFileSystem& fs_;                 ///< Storage backend.
    std::string path_;                ///< Audit file path.
    std::mutex file_mu_;              ///< One write of the file at a time; taken before mu_.
    mutable std::mutex mu_;           ///< Guards everything below: hub and console threads append. Never held during a file operation.
    size_t max_entries_;              ///< Entry bound (oldest dropped).
    std::deque<AuditEntry> entries_;   ///< Retained entries.
    uint64_t next_seq_ = 1;           ///< Next entry sequence.
};

/// @brief Copy of a document without its secrets, for readers that only look.
/// @param doc Document.
/// @return The copy.
ConfigDocument without_secrets(const ConfigDocument& doc);

/// @brief Configuration service: get/set by origin rules, signed HQ pushes, drift reporting.
class ConfigService
{
  public:
    /// @brief Bind the service to the /pst store and a filesystem.
    /// @param pst /pst store.
    /// @param fs Storage backend.
    ConfigService(PstStore& pst, IFileSystem& fs) : pst_(pst), fs_(fs)
    {
    }

    /// @brief Register a per-daemon JSON schema (validated at load; rejected with a clear file-and-line error).
    /// @param daemon Daemon the schema describes.
    /// @param schema JSON Schema for its config.
    void set_schema(const std::string& daemon, const JValue& schema)
    {
        std::lock_guard<std::mutex> lk(write_mu_);
        schemas_[daemon] = schema;
    }

    /// @brief Get the effective config of a daemon. Answers from memory, also while a change is being stored.
    /// @param daemon Daemon to read.
    /// @return The effective config, or an error.
    Result<ConfigDocument> get(const std::string& daemon) const;
    /// @brief A document and the pending change it contains.
    struct Delivery
    {
        Result<ConfigDocument> doc;   ///< The document.
        std::string change_id;        ///< Empty when no change of this daemon waits.
    };
    /// @brief Get both as they belong together; waits for a change that is being stored.
    /// @param daemon Daemon to deliver to.
    Delivery for_delivery(const std::string& daemon) const;
    /// @brief Drift report: actual effective config so HQ can compare against intent.
    /// @param daemon Daemon to report on.
    /// @return The drift report as JSON.
    std::string drift_report_json(const std::string& daemon) const;

    /// @brief Outcome of a config set.
    struct SetResult
    {
        std::vector<std::string> rejected;   ///< Protected paths not overwritten.
        std::string error;                  ///< Empty on success.
        bool ok = false;                    ///< Overall success.
        std::string change_id;              ///< Set when the change waits for confirm_change().
        uint32_t confirm_within_s = 0;      ///< Seconds until it is undone.
    };
    /// @brief Set: merges incoming values by origin rules.
    ///
    /// @param daemon Target daemon.
    /// @param yaml_text Incoming YAML.
    /// @param origin Claimed origin of the values.
    /// @param force Overwrite protected local keys when true.
    /// @return Rejected paths and error text.
    SetResult set(const std::string& daemon, const std::string& yaml_text, Origin origin, bool force);

    /// @brief Checks a complete document beyond its schema; returns one line per problem.
    using Validator = std::function<std::vector<std::string>(const JValue& document)>;
    /// @brief Register the cross-field rules of a daemon, checked on the merged document.
    /// @param daemon Daemon the rules belong to.
    /// @param v The rules.
    void set_validator(const std::string& daemon, Validator v)
    {
        std::lock_guard<std::mutex> lk(write_mu_);
        validators_[daemon] = std::move(v);
    }

    /// @name Confirm or undo (§7.2)
    ///
    /// A change that can cut the connection is undone unless it is confirmed in
    /// time. The previous document is written to /pst before the new one, so a
    /// power cut in between is undone on the next start.
    /// @{
    /// @brief What became of a pending change.
    struct ChangeEvent
    {
        std::string change_id;              ///< The change; empty when nothing happened.
        std::string state;                  ///< "pending", "confirmed" or "reverted".
        std::string reason;                 ///< Why.
    };
    /// @brief True when going from the first to the second document can cut the connection.
    using CutsConnection = std::function<bool(const JValue& before, const JValue& after)>;
    /// @brief Guard the changes of one daemon, and undo a change that was pending when power was lost.
    /// @param daemon Daemon to guard.
    /// @param cuts Which changes need a confirmation.
    /// @param clock Monotonic time.
    /// @param hq_online True while HQ is connected.
    /// @return Id of a change that was undone, or empty.
    std::string guard_changes(const std::string& daemon, CutsConnection cuts, TimeSource& clock, std::function<bool()> hq_online);
    /// @brief Keep a pending change.
    /// @param change_id Id from set().
    /// @return ok(), NotFound when it does not wait any more, Unavailable until the daemon has applied it.
    Error confirm_change(const std::string& change_id);
    /// @brief Undo a pending change now.
    /// @param change_id Id from set().
    /// @param reason Why, for the event.
    /// @return What happened, NotFound when it does not wait any more, or Io when the old settings could not be stored; then it is tried again at the deadline.
    Result<ChangeEvent> revert_change(const std::string& change_id, const std::string& reason);
    /// @brief Id of the change that waits, or empty.
    std::string pending_change() const;
    /// @brief Note that a pending change goes to its daemon.
    /// @param change_id Change contained in the delivery.
    /// @param revision Delivery revision; 0 when it could not be sent.
    void change_delivered(const std::string& change_id, uint64_t revision);
    /// @brief Note the answer of the daemon; a refused change is undone at once.
    /// @param revision Delivery revision.
    /// @param applied False when the daemon refused it.
    /// @param reason Why it was refused.
    /// @return What happened.
    ChangeEvent change_acked(uint64_t revision, bool applied, const std::string& reason);
    /// @brief Undo or keep a change whose time is over.
    /// @return What happened.
    ChangeEvent check_change();
    /// @brief True when the pending change should be sent to its daemon now.
    bool delivery_due() const;
    /// @brief Replace several documents at once, for a restore from a backup.
    ///
    /// Guarded settings that can cut the connection are undone like a change
    /// from HQ: by themselves, when they do not work out. Nobody has to confirm.
    /// @param documents New documents, by daemon.
    /// @param store Writes them all, or none.
    /// @return The result, with a change id when guarded settings are on trial.
    SetResult replace(const std::map<std::string, ConfigDocument>& documents, const std::function<Error()>& store);
    /// @brief How a push from HQ went.
    struct PushResult
    {
        /// @brief Whether it can be answered.
        enum class Outcome
        {
            Applied,    ///< All documents are stored.
            Invalid,    ///< Refused; nothing was changed.
            Later       ///< Nothing was changed, but trying again may help.
        };
        Outcome outcome = Outcome::Applied;   ///< See Outcome.
        std::string error;                    ///< Why not.
        std::vector<std::string> kept;        ///< "daemon.path" of settings made on the device, which stay.
        std::string change_id;                ///< Set while network settings are on trial.
    };
    /// @brief Merge documents from HQ: all of them, or none.
    /// @param documents YAML by daemon.
    /// @param store Writes the merged documents, or none of them.
    /// @return What happened.
    PushResult push(const std::map<std::string, std::string>& documents, const std::function<Error(const std::map<std::string, ConfigDocument>&)>& store);
    /// @brief What became of a guarded change.
    struct ChangeState
    {
        bool waiting = false;    ///< Still on trial.
        std::string change_id;   ///< Id it waits under; differs when a further change joined it.
        bool undone = false;     ///< The previous settings are back.
        std::string reason;      ///< Why.
    };
    /// @brief Look up a guarded change.
    /// @param change_id The change.
    /// @return Its state; neither waiting nor undone means that it stays.
    ChangeState change_state(const std::string& change_id) const;
    /// @brief The guarded change that waits, and the last one that was undone.
    struct Trial
    {
        std::string change_id;      ///< Empty when none waits.
        bool applied = false;       ///< The daemon has applied it.
        ChangeEvent undone;         ///< Empty id when none was undone since the start.
    };
    /// @brief Look at the guarded change.
    Trial trial() const;
    /// @}

    /// @brief Check a complete document. Call within exclusive().
    /// @param daemon Daemon it is for.
    /// @param doc The document.
    /// @return One line per problem.
    std::vector<std::string> problems(const std::string& daemon, const ConfigDocument& doc) const;

    /// @brief Work on the stored documents while nothing else changes one.
    /// @param f The work; must not call this service, except problems() and pending_change().
    /// @return What f returned.
    template <class F> auto exclusive(F&& f) const
    {
        std::lock_guard<std::mutex> lk(write_mu_);
        return f();
    }

  private:
    /// @brief A change that waits for its confirmation.
    struct Pending
    {
        std::string id;                     ///< Change id; empty when none waits.
        std::string yaml;                   ///< Previous document.
        std::string origins;                ///< Previous origins.
        bool by_operator = false;           ///< Set locally, so someone can confirm it.
        bool hq_before = false;             ///< HQ was connected before the change.
        uint64_t deliver_at_ns = 0;         ///< Not before: the reply has to get out first.
        uint64_t deadline_ns = 0;           ///< Undone from here on.
        uint64_t revision = 0;              ///< Delivery that carries it, 0 = not sent.
        bool applied = false;               ///< The daemon has applied it.
    };
    /// @param store Writes the new document; it may write others with it.
    SetResult save(const std::string& daemon, const ConfigDocument* before, const ConfigDocument& after, Origin origin, const std::function<Error()>& store);
    ChangeEvent undo(const std::string& reason);
    Result<ConfigDocument> merge(const std::string& daemon, const std::string& yaml_text, Origin origin, bool force, const ConfigDocument* current, std::vector<std::string>* rejected) const;
    Error forget();
    void set_pending(const Pending& next);

    // Whatever changes a document or a member below holds write_mu_, also while
    // it waits for the disk. What readers ask for changes with mu_ held as well,
    // and mu_ is never held during a file operation, so readers take only that.
    mutable std::mutex write_mu_;          ///< One change at a time.
    mutable std::mutex mu_;                ///< Guards pending_, undone_ and clock_ for readers; taken after write_mu_.
    PstStore& pst_;                       ///< /pst store (not owned).
    IFileSystem& fs_;                      ///< Storage backend.
    std::map<std::string, Validator> validators_;    ///< Cross-field rules per daemon.
    std::string guarded_;                 ///< Daemon whose changes are guarded.
    CutsConnection cuts_;                 ///< Which changes need a confirmation.
    TimeSource* clock_ = nullptr;         ///< Monotonic time (not owned).
    std::function<bool()> hq_online_;     ///< HQ connection state.
    Pending pending_;                     ///< The change that waits.
    ChangeEvent undone_;                  ///< The last change that was undone.
    std::map<std::string, JValue> schemas_;          ///< Per-daemon schemas.
};

} // namespace istate
} // namespace instr
