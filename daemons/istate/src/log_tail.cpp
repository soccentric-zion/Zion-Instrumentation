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
 * @file daemons/istate/src/log_tail.cpp
 * @brief one reader of the live log: filter, limits and the hand-over to its writer thread (REQ §7.7, §3.3)
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include "instr/istate/log_tail.h"

#include <algorithm>
#include <chrono>

#include "common.pb.h"

namespace instr
{
/// @brief istate: /pst owner, spoke orchestrator and HQ northbound bridge (R4, §7.1).
namespace istate
{

namespace
{
constexpr uint64_t kSecond = 1'000'000'000ull;
}

Result<int> severity_of_level(const std::string& level)
{
    if (level.empty() || level == "TRACE" || level == "DEBUG" || level == "INFO") return Result<int>::good(common::SEV_INFO);
    if (level == "WARNING") return Result<int>::good(common::SEV_WARNING);
    if (level == "ERROR") return Result<int>::good(common::SEV_MAJOR); // as logmanager maps it
    if (level == "CRITICAL") return Result<int>::good(common::SEV_CRITICAL);
    return Result<int>::fail(Errc::InvalidArgument, "min_level must be TRACE, DEBUG, INFO, WARNING, ERROR or CRITICAL", "logs");
}

void LogTail::offer(TailedLine line)
{
    const auto& s = wanted_.sources;
    if (!s.empty() && std::find(s.begin(), s.end(), line.source) == s.end()) return;
    if (line.severity < wanted_.min_severity || line.mono_ns < wanted_.since_mono_ns) return;
    const uint64_t now = ts_.mono_ns();
    std::lock_guard<std::mutex> lk(mu_);
    if (now - window_ns_ >= kSecond)
    {
        window_ns_ = now;
        in_window_ = 0;
    }
    if (queue_.size() >= kMaxQueued || (wanted_.max_rate_per_s > 0 && in_window_ >= wanted_.max_rate_per_s))
    {
        ++left_out_;
        return;
    }
    ++in_window_;
    queue_.push_back(std::move(line));
    cv_.notify_one();
}

void LogTail::run(const std::function<bool(const TailedLine&)>& write, const std::function<bool()>& gone)
{
    uint64_t told_ns = started_ns_;
    while (!gone())
    {
        const uint64_t now = ts_.mono_ns();
        const bool over = wanted_.timeout_s > 0 && now - started_ns_ >= wanted_.timeout_s * kSecond;
        std::deque<TailedLine> lines;
        {
            std::unique_lock<std::mutex> lk(mu_);
            if (!over) cv_.wait_for(lk, std::chrono::milliseconds(200), [this] { return !queue_.empty(); });
            lines.swap(queue_);
            if (left_out_ > 0 && (over || now - told_ns >= kSecond))
            {
                lines.push_back({now, "istate", common::SEV_WARNING, std::to_string(left_out_) + " log lines left out"});
                left_out_ = 0;
                told_ns = now;
            }
        }
        for (const auto& l : lines)
            if (!write(l)) return;
        if (over) return;
    }
}

} // namespace istate
} // namespace instr
