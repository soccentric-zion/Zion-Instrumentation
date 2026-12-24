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
 * @file daemons/istate/include/instr/istate/http_transfer.h
 * @brief HTTPS file transfers for HQ commands: size and SHA-256 checked, resumable, streamed from and to disk.
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#pragma once
#include <cstdint>
#include <functional>
#include <string>

#include "instr/common/error.h"

namespace instr
{
/// @brief istate: /pst owner, spoke orchestrator and HQ northbound bridge (R4, §7.1).
namespace istate
{

/// @brief Trust, retry and timeout settings for HttpTransfer.
struct TransferOptions
{
    std::string ca_file = "/etc/ssl/certs/ca-certificates.crt"; ///< System trust store.
    std::string ca_pem;                ///< Extra trusted CA from HQ pairing; empty for none.
    int attempts = 6;                  ///< Tries before a transient failure is final.
    double backoff_base_s = 2.0;       ///< First retry delay.
    double backoff_max_s = 60.0;       ///< Retry delay cap.
    long connect_timeout_s = 20;       ///< TCP and TLS set-up limit.
    long stall_timeout_s = 60;         ///< Give up a try when no data moves for this long.
    int64_t max_download_bytes_per_s = 0; ///< Download speed limit; 0 = none.
};

/// @brief One file to fetch.
struct DownloadRequest
{
    std::string url;               ///< https URL.
    std::string dest;              ///< Final path; written as dest + ".part" and renamed once verified.
    uint64_t size_bytes = 0;       ///< Exact size; 0 when HQ did not state one.
    std::string sha256;            ///< Expected SHA-256, hex; empty when HQ did not state one.
    uint64_t max_bytes = 0;        ///< Upper limit when size_bytes is 0; one of the two is required.
};

/// @brief HTTPS client for artifacts and backups. One instance may be used from several threads.
class HttpTransfer
{
  public:
    /// @brief Called as data moves (done, total); return false to cancel.
    using Progress = std::function<bool(uint64_t, uint64_t)>;

    /// @brief Construct a client.
    /// @param opts Trust, retry and timeout settings.
    explicit HttpTransfer(TransferOptions opts);

    /// @brief Fetch a file to disk (mode 0600), resuming a partial one.
    ///
    /// The file appears at its destination only after its size and SHA-256
    /// match. A partial file survives a failure or a restart and is continued
    /// when the request states a SHA-256; without one it is started again.
    /// @param req What to fetch and how to check it.
    /// @param progress Optional progress callback.
    /// @return ok(), or why it failed. SignatureInvalid means wrong contents.
    Error download(const DownloadRequest& req, const Progress& progress = {}) const;

    /// @brief PUT a file to a signed URL.
    /// @param url https URL.
    /// @param path File to send.
    /// @param progress Optional progress callback.
    /// @return ok(), or why it failed.
    Error upload(const std::string& url, const std::string& path, const Progress& progress = {}) const;

  private:
    TransferOptions opts_; ///< Settings.
};

/// @brief SHA-256 of a file, read in blocks.
/// @param path File to hash.
/// @return Lowercase hex digest, or the read error.
Result<std::string> sha256_file(const std::string& path);

} // namespace istate
} // namespace instr
