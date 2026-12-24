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
 * @file lib/common/src/atomic_file.cpp
 * @brief Implementation of atomic file writes: temp, fsync, rename, directory fsync, plus SHA-256 checksum and redundant backup sidecars (REQ §, §).
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include "instr/common/atomic_file.h"

#include <unistd.h>

#include "instr/common/crypto.h"

namespace instr
{

/// @brief Plain atomic write (no checksum sidecars); temp = path + ".tmp-<pid>".
/// @param fs Filesystem to write through.
/// @param path Final destination path.
/// @param data Complete contents to write.
/// @return ok() on success, or the underlying I/O error.
Error AtomicFile::write(IFileSystem& fs, const std::string& path, const std::string& data)
{
    std::string tmp = path + ".tmp-" + std::to_string(::getpid());
    Error e = fs.write(tmp, data);
    if (!e.ok()) return e;
    e = fs.fsync_path(tmp);
    if (!e.ok())
    {
        fs.remove(tmp, false);
        return e;
    }
    e = fs.rename(tmp, path);
    if (!e.ok())
    {
        fs.remove(tmp, false);
        return e;
    }
    // fsync the containing directory so the rename is durable.
    size_t pos = path.find_last_of('/');
    if (pos != std::string::npos && pos > 0) fs.fsync_path(path.substr(0, pos));
    return Error::none();
}

namespace
{

/// @brief Does a copy match its own checksum?
/// @param fs Filesystem to read through.
/// @param copy Path of the copy.
/// @param data Receives the contents.
/// @return True when it does.
bool intact(IFileSystem& fs, const std::string& copy, std::string* data)
{
    auto d = fs.read(copy);
    auto sum = fs.read(copy + ".checksum");
    if (!d.ok() || !sum.ok() || crypto::sha256(*d).hex() != *sum) return false;
    *data = *d;
    return true;
}

/// @brief Write one copy, contents then checksum.
/// @param fs Filesystem to write through.
/// @param copy Path of the copy.
/// @param data Complete contents.
/// @return ok(), or the underlying I/O error.
Error write_copy(IFileSystem& fs, const std::string& copy, const std::string& data)
{
    Error e = AtomicFile::write(fs, copy, data);
    return e.ok() ? AtomicFile::write(fs, copy + ".checksum", crypto::sha256(data).hex()) : e;
}

} // namespace

/// @brief Atomic write with .checksum and .bak redundant copy.
/// @param fs Filesystem to write through.
/// @param path Final destination path.
/// @param data Complete contents to write.
/// @return ok() on success, or the underlying I/O error.
Error AtomicFile::write_protected(IFileSystem& fs, const std::string& path, const std::string& data)
{
    // One copy at a time: whatever the interruption point, the copy not being
    // written still matches its own checksum, so a power cut yields the old
    // contents or the new ones (REQ §4/§6). That needs an intact backup, which
    // an earlier interrupted write may have spoiled.
    std::string old, spare;
    if (intact(fs, path, &old) && !intact(fs, backup_path(path), &spare))
    {
        Error e = write_copy(fs, backup_path(path), old);
        if (!e.ok()) return e;
    }
    for (const std::string& copy : {path, backup_path(path)})
    {
        Error e = write_copy(fs, copy, data);
        if (!e.ok()) return e;
    }
    return Error::none();
}

/// @brief Read a protected file, falling back to the .bak copy on checksum mismatch.
///
/// Returns Corrupt only when both primary and backup fail (REQ §11: /pst
/// corrupt → fall back to the redundant copy; if both fail, boot
/// unprovisioned).
///
/// @param fs Filesystem to read through.
/// @param path Protected file path.
/// @return Verified contents, or a Corrupt/Io error.
Result<std::string> AtomicFile::read_protected(IFileSystem& fs, const std::string& path)
{
    auto primary = fs.read(path);
    if (primary.ok())
    {
        auto sum = fs.read(checksum_path(path));
        if (!sum.ok()) return primary; // no checksum recorded — unprotected legacy file
        if (crypto::sha256(*primary).hex() == *sum) return primary;
        // Primary fails its checksum: fall to the redundant copy; the failing
        // primary is never silently returned (REQ §11).
    }
    auto bak = fs.read(backup_path(path));
    if (bak.ok())
    {
        auto bsum = fs.read(backup_path(path) + ".checksum");
        if (bsum.ok() && crypto::sha256(*bak).hex() == *bsum) return bak;
        if (!fs.exists(backup_path(path) + ".checksum")) return bak; // legacy backup
    }
    return Result<std::string>::fail(Error::make(Errc::Corrupt, "both primary and redundant copy failed checks", path));
}

} // namespace instr