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
 * @file daemons/istate/include/instr/istate/log_tail.h
 * @brief one reader of the live log: filter, limits and the hand-over to its writer thread (REQ §7.7, §3.3)
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#pragma once
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "instr/common/error.h"
#include "instr/common/timestamps.h"

namespace instr
{
/// @brief istate: /pst owner, spoke orchestrator and HQ northbound bridge (R4, §7.1).
namespace istate
{

/// @brief One line of the live log.
struct TailedLine
{
    uint64_t mono_ns = 0;   ///< Device time.
    std::string source;     ///< Where it comes from.
    int severity = 0;       ///< common.Severity.
    std::string message;    ///< Text.
};

/// @brief Which lines a reader wants (istate.TailSpec).
struct TailWanted
{
    std::vector<std::string> sources;   ///< Empty = all.
    int min_severity = 0;               ///< common.Severity.
    uint64_t since_mono_ns = 0;         ///< Only lines from here on.
    uint32_t max_rate_per_s = 0;        ///< 0 = no limit.
    uint32_t timeout_s = 0;             ///< 0 = until the reader leaves.
};

/// @brief Severity of a log level name.
/// @param level TRACE to CRITICAL, or empty for everything.
/// @return common.Severity, or InvalidArgument.
Result<int> severity_of_level(const std::string& level);

/// @brief Lines arrive on any thread, and exactly one thread writes them out.
///
/// A gRPC stream allows one write at a time, and a slow reader must not hold up
/// the log for everybody else.
class LogTail
{
  public:
    /// @brief Start a tail.
    /// @param wanted Filter and limits.
    /// @param ts Clock.
    LogTail(TailWanted wanted, TimeSource& ts) : wanted_(std::move(wanted)), ts_(ts), started_ns_(ts.mono_ns())
    {
    }
    /// @brief Take a line if it is wanted. Any thread; never waits for the reader.
    /// @param line The line.
    void offer(TailedLine line);
    /// @brief Write lines until the reader is gone or the time is over. Calls @p write from this thread only.
    /// @param write Returns false when the reader is gone.
    /// @param gone True when the reader is gone.
    void run(const std::function<bool(const TailedLine&)>& write, const std::function<bool()>& gone);

  private:
    static constexpr size_t kMaxQueued = 1000;   ///< Lines held for a slow reader.

    const TailWanted wanted_;        ///< Filter and limits.
    TimeSource& ts_;                 ///< Clock (not owned).
    const uint64_t started_ns_;      ///< Start of the tail.
    std::mutex mu_;                  ///< Guards everything below.
    std::condition_variable cv_;     ///< Signals a new line.
    std::deque<TailedLine> queue_;   ///< Lines to write.
    uint64_t left_out_ = 0;          ///< Lines dropped since the last note about it.
    uint64_t window_ns_ = 0;         ///< Start of the current second.
    uint32_t in_window_ = 0;         ///< Lines taken in it.
};

} // namespace istate
} // namespace instr
