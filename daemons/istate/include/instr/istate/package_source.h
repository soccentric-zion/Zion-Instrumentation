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
 * @file daemons/istate/include/instr/istate/package_source.h
 * @brief update packages on their way to the ota spoke, chunk by chunk (REQ §7.9)
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#pragma once
#include <atomic>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>

#include "instr/common/error.h"

namespace instr
{
/// @brief istate: /pst owner, spoke orchestrator and HQ northbound bridge (R4, §7.1).
namespace istate
{

/// @brief Largest piece of a package that travels in one message.
inline constexpr size_t kPackageChunk = 256 * 1024;

/// @brief Where an update package comes from: a file, an HTTP download, a gRPC stream.
///
/// Calls never overlap, but they do not all come from the thread that created it.
class PackageSource
{
  public:
    virtual ~PackageSource() = default;
    /// @brief Continue at @p offset.
    ///
    /// Called before the first read, with the number of bytes the device already
    /// holds, and again after an interruption.
    /// @param offset Byte offset from the start of the package.
    /// @return ok(), or an error when the source cannot go there.
    virtual Error seek(uint64_t offset) = 0;
    /// @brief Read the next piece; may block.
    /// @param max Most bytes to return.
    /// @return The bytes, empty at the end, or why the source broke.
    virtual Result<std::string> read(size_t max) = 0;
};

/// @brief A package in a local file.
class FilePackageSource : public PackageSource
{
  public:
    /// @brief Open the file; a missing one is reported by seek().
    /// @param path File to read.
    explicit FilePackageSource(const std::string& path);
    ~FilePackageSource() override;
    FilePackageSource(const FilePackageSource&) = delete;
    FilePackageSource& operator=(const FilePackageSource&) = delete;
    Error seek(uint64_t offset) override;
    Result<std::string> read(size_t max) override;

  private:
    std::string path_;           ///< For messages.
    std::FILE* file_ = nullptr;  ///< Open file.
};

/// @brief The packages istate currently offers to the ota spoke, by unguessable id.
class TransferTable
{
  public:
    /// @brief Writes one chunk to the spoke; false when it is gone.
    using WriteFn = std::function<bool(const std::string&)>;

    /// @brief Offer a source.
    /// @param source Package to offer.
    /// @return The transfer id.
    Result<std::string> offer(std::shared_ptr<PackageSource> source);
    /// @brief Send a package from @p offset to the end. A newer call for the same id ends this one.
    /// @param id Transfer id.
    /// @param offset Where to start.
    /// @param write Receives the chunks.
    /// @return ok() when everything was sent.
    Error serve(const std::string& id, uint64_t offset, const WriteFn& write);
    /// @brief Stop offering. The source is not used after this returns.
    /// @param id Transfer id.
    /// @param unblock Called when a read hangs for more than a few seconds; must make it return.
    void withdraw(const std::string& id, const std::function<void()>& unblock = nullptr);

  private:
    /// @brief One offered package.
    struct Transfer
    {
        std::shared_ptr<PackageSource> source;   ///< The package.
        std::timed_mutex use;                    ///< Held while the source is in use.
        std::atomic<uint64_t> generation{0};     ///< Bumped by each serve() and by withdraw().
        std::atomic<bool> closed{false};         ///< Set by withdraw().
    };
    std::mutex mu_;                                        ///< Guards transfers_.
    std::map<std::string, std::shared_ptr<Transfer>> transfers_;   ///< Offers by id.
};

} // namespace istate
} // namespace instr
