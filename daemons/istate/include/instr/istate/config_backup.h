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
 * @file daemons/istate/include/instr/istate/config_backup.h
 * @brief what goes into a backup, and putting it back all at once (REQ §7.10, §6)
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#pragma once
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "instr/common/config.h"
#include "instr/common/filesystem.h"
#include "instr/common/json.h"
#include "instr/istate/pst.h"

namespace instr
{
/// @brief istate: /pst owner, spoke orchestrator and HQ northbound bridge (R4, §7.1).
namespace istate
{

/// @brief istate's half of backup and restore; the archives themselves belong to the backup daemon.
///
/// A backup holds the configuration of every daemon and nothing else: not the
/// HQ pairing, no private key, no web account. Factory data, SSH host keys and
/// the machine id stay with the device and need no backup.
class ConfigBackup
{
  public:
    /// @brief Files by name, "<daemon>/config.yaml" or "<daemon>/origins.yaml".
    using Files = std::map<std::string, std::string>;
    /// @brief Finds the JSON schema of a daemon's configuration.
    using SchemaFn = std::function<Result<JValue>(const std::string& daemon)>;

    /// @brief Bind to the store.
    /// @param pst The /pst store.
    /// @param fs Storage backend.
    ConfigBackup(PstStore& pst, IFileSystem& fs) : pst_(pst), fs_(fs)
    {
    }

    /// @brief Install the schemas a restored configuration must satisfy.
    /// @param f Schema lookup; without one only the YAML itself is checked.
    void set_schemas(SchemaFn f)
    {
        schemas_ = std::move(f);
    }

    /// @brief The current configuration.
    /// @return The files, or an error when one cannot be read: a backup that silently lacks a file is worse than none.
    Result<Files> snapshot() const;
    /// @brief This device's archive key, created on first use.
    ///
    /// It lives in factory/, so a factory reset keeps it and older archives stay
    /// readable. It never leaves the device: an archive restores only where it was made.
    /// @return 32 bytes.
    Result<std::string> archive_key();
    /// @brief Check everything, then replace the configuration completely or not at all.
    ///
    /// A daemon that the archive does not mention keeps its configuration.
    /// @param files Files from a checked archive.
    /// @param schema_version Schema version they were written under.
    /// @return ok(), or why nothing was changed.
    Error commit(const Files& files, const std::string& schema_version);
    /// @brief Bring files written by another release up to this one's defaults (ConfigDocument::merge_release).
    /// @param files Files from a checked archive.
    /// @param defaults Default YAML per daemon.
    /// @return The files; one that cannot be read stays as it is, for documents() to refuse.
    Files carried_over(Files files, const std::map<std::string, std::string>& defaults) const;
    /// @brief The configuration documents among some files.
    /// @param files Files from a checked archive.
    /// @return The documents by daemon, or what is wrong with the files.
    Result<std::map<std::string, ConfigDocument>> documents(const Files& files) const;
    /// @brief Finish a restore that a power cut interrupted. Call before the configuration is read.
    /// @return True when there was one.
    Result<bool> finish_pending();

  private:
    /// @brief One set of changes to /pst/system.
    struct Change
    {
        Files write;                       ///< Files to write.
        std::vector<std::string> remove;   ///< Files to remove.
        std::string schema_version;        ///< Version to record.
    };
    Error validate(const Files& files) const;
    /// @brief Write the journal, make the change, delete the journal.
    Error run(const Change& c);
    Error apply(const Change& c);
    std::string journal() const
    {
        return pst_.path("system/.restore");
    }

    PstStore& pst_;       ///< The /pst store.
    IFileSystem& fs_;     ///< Storage backend.
    SchemaFn schemas_;    ///< Schema lookup.
    std::mutex mu_;       ///< One restore at a time; guards the key file.
};

} // namespace istate
} // namespace instr
