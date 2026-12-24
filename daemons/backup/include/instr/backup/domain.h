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
 * @file daemons/backup/include/instr/backup/domain.h
 * @brief backup domain logic: encrypted configuration archives, full validation before a restore, retention (REQ §7.10)
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "instr/common/crypto.h"
#include "instr/common/error.h"
#include "instr/common/filesystem.h"

namespace instr
{
/// @brief Backup daemon: encrypted archives, restore and reset (§7.10).
namespace backup
{
/// @brief Pure domain logic for this daemon: no transport, no sockets, fully unit-testable.
namespace domain
{

/// @brief Largest archive accepted or made. Configurations are a few hundred KiB at most.
inline constexpr size_t kMaxArchive = 2 * 1024 * 1024;

/// @brief Configuration files by name: "networkd/config.yaml" → contents.
using FileSet = std::map<std::string, std::string>;

/// @brief What istate hands out for one backup or restore. Never written to disk here.
struct Snapshot
{
    FileSet files;                    ///< Current configuration.
    std::string key;                  ///< This device's archive key, 32 bytes.
    std::string device_serial;        ///< This device.
    std::string hardware_revision;    ///< Its board revision.
    std::string schema_version;       ///< Configuration schema version.
    std::string firmware_version;     ///< Suite version.
    uint64_t budget_bytes = 0;        ///< Space all archives together may use; 0 = no limit.
};

/// @brief Manifest embedded in every backup archive.
struct BackupManifest
{
    std::string device_serial;                    ///< Originating device.
    std::string hardware_revision;                ///< Board revision.
    std::string schema_version;                   ///< Configuration schema version.
    std::string firmware_version;                 ///< Build version at backup time.
    int64_t created_unix_s = 0;                   ///< Creation time.
    std::map<std::string, std::string> sha256;    ///< Every file in the archive with its digest.
};

/// @brief A stored archive.
struct ArchiveInfo
{
    std::string name;               ///< Archive file name.
    uint64_t size_bytes = 0;        ///< Archive size.
    std::string sha256;             ///< Archive digest.
    int64_t created_unix_s = 0;     ///< Creation time, from the name.
};

/// @brief An archive that passed every check.
struct OpenArchive
{
    BackupManifest manifest;   ///< Its manifest.
    FileSet files;             ///< Its files.
};

/// @brief One line of a restore preview.
struct PreviewEntry
{
    std::string path;      ///< Affected file.
    std::string action;    ///< add / replace / unchanged / keep.
    std::string detail;    ///< Human-readable detail.
};

/// @brief Options of the engine.
struct BackupOptions
{
    ///< HQ's X25519 public key (32 raw bytes). An archive sealed to it is
    // unreadable to anything between the device and HQ — including whatever
    // holds the local archive key (§7.10).
    std::string hq_public_key;
};

/// @brief Makes, checks and keeps archives in one directory.
class BackupEngine
{
  public:
    /// @brief Bind the engine.
    /// @param fs Storage backend.
    /// @param dir Archive directory.
    /// @param opts Options.
    BackupEngine(IFileSystem& fs, std::string dir, BackupOptions opts = {}) : fs_(fs), dir_(std::move(dir)), opts_(std::move(opts))
    {
    }

    /// @brief True for a name this engine gives out. Everything else is refused, paths above all.
    /// @param name Name to check.
    /// @return True when valid.
    static bool valid_name(const std::string& name);
    /// @brief Build an archive: manifest and files, encrypted with the device's key.
    /// @param snap What to archive.
    /// @param now_unix_s Creation time.
    /// @return The archive bytes, or an error; without a key there is no archive.
    static Result<std::string> seal(const Snapshot& snap, int64_t now_unix_s);
    /// @brief Decrypt an archive and check all of it against its manifest and this device.
    /// @param blob Archive bytes.
    /// @param snap This device's key, revision and schema version.
    /// @return The contents, or the first thing that is wrong.
    static Result<OpenArchive> open(const std::string& blob, const Snapshot& snap);
    /// @brief What restoring would change.
    /// @param archive Checked archive.
    /// @param current Current configuration.
    /// @return One entry per file on either side.
    static std::vector<PreviewEntry> preview(const OpenArchive& archive, const FileSet& current);

    /// @brief Make an archive, store it atomically, then apply the retention rules.
    /// @param snap What to archive.
    /// @param now_unix_s Creation time.
    /// @param retain Most archives to keep.
    /// @return The stored archive.
    Result<ArchiveInfo> create(const Snapshot& snap, int64_t now_unix_s, uint32_t retain);
    /// @brief Read a stored archive.
    /// @param name Archive name.
    /// @return Its bytes.
    Result<std::string> read(const std::string& name) const;
    /// @brief Stored archives, newest first.
    std::vector<ArchiveInfo> list() const;
    /// @brief Delete the oldest archives beyond the count or the space. The newest always stays.
    /// @param retain Most archives to keep.
    /// @param budget_bytes Most bytes to keep; 0 = no limit.
    void prune(uint32_t retain, uint64_t budget_bytes);

    /// @brief Seal plaintext for upload to HQ (§7.10).
    ///
    /// Local archives are sealed with a key derived from device identity;
    /// archives going to HQ are sealed to HQ's public key instead — different
    /// threat models: the local key protects an archive at rest on the device,
    /// HQ's key protects it in transit and at rest in the cloud. Ephemeral
    /// X25519: a fresh keypair per archive, the shared secret run through
    /// HKDF; the ephemeral public key travels with the ciphertext, so HQ needs
    /// only its own private key to open it and the device keeps no long-term
    /// secret that could decrypt what it has already uploaded. Layout:
    /// "AHQ1" || ephemeral_pub(32) || aead_seal(...).
    ///
    /// @param plaintext Bytes to seal.
    /// @return Sealed token, or an error when no HQ key is configured.
    Result<std::string> seal_for_hq(const std::string& plaintext) const;
    /// @brief Open a seal_for_hq() token with HQ's private key.
    /// @param sealed Token produced by seal_for_hq().
    /// @param hq_private_key HQ's X25519 private key.
    /// @return The plaintext, or an error.
    static Result<std::string> open_from_hq(const std::string& sealed, const std::string& hq_private_key);
    /// @brief True when an HQ public key is configured (upload possible).
    bool hq_upload_available() const
    {
        return opts_.hq_public_key.size() == 32;
    }

  private:
    IFileSystem& fs_;        ///< Storage backend.
    std::string dir_;        ///< Archive directory.
    BackupOptions opts_;     ///< Options.
};

} // namespace domain
} // namespace backup
} // namespace instr
