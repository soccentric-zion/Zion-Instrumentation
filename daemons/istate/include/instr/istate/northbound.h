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
 * @file daemons/istate/include/instr/istate/northbound.h
 * @brief event timeline and live log tail fanout (REQ §7.1). Reports to HQ are in hq_outbox.h.
 *
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#pragma once
#include <atomic>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "instr/common/backoff.h"
#include "instr/common/timestamps.h"

namespace instr
{
/// @brief istate: /pst owner, spoke orchestrator and HQ northbound bridge (R4, §7.1).
namespace istate
{

/// @brief Event timeline: single ordered per-device stream (§7.1).
struct TimelineRecord
{
    uint64_t seq = 0;        ///< Monotonic event sequence.
    Stamp ts;                ///< Event timestamp.
    std::string kind;        ///< boot / config_change / alarm / fault / update / restart / audit.
    std::string actor;       ///< Who produced it.
    std::string detail_json; ///< Event detail.
};

/// @brief Bounded event timeline with sequence-based queries.
class EventTimeline
{
  public:
    /// @brief Construct a timeline with an event bound.
    /// @param max_events Event bound.
    EventTimeline(size_t max_events) : max_events_(max_events)
    {
    }
    /// @brief Append a stamped event (oldest evicted past the bound).
    /// @param kind Event kind.
    /// @param actor Who produced it.
    /// @param detail_json Event detail.
    /// @param ts Clock for stamping.
    void append(const std::string& kind, const std::string& actor, const std::string& detail_json, TimeSource& ts);
    /// @brief Retained events, oldest first.
    /// @return Retained events, oldest first.
    std::deque<TimelineRecord> events() const
    {
        std::lock_guard<std::mutex> lk(mu_);
        return events_;
    }
    /// @brief Called with every new record, outside the lock.
    /// @param f Callback.
    void set_listener(std::function<void(const TimelineRecord&)> f)
    {
        std::lock_guard<std::mutex> lk(mu_);
        listener_ = std::move(f);
    }
    /// @brief Events with sequence greater than @p seq.
    /// @param seq Sequence to query after.
    /// @return Events with sequence greater than @p seq.
    std::vector<TimelineRecord> since(uint64_t seq) const;
    /// @brief Events currently retained.
    size_t size() const
    {
        std::lock_guard<std::mutex> lk(mu_);
        return events_.size();
    }

  private:
    mutable std::mutex mu_;               ///< Spokes, the UI and HQ append from their own threads.
    std::function<void(const TimelineRecord&)> listener_;   ///< New record callback.
    std::deque<TimelineRecord> events_;   ///< Retained events, oldest first.
    size_t max_events_;                   ///< Event bound.
    uint64_t next_seq_ = 1;               ///< Next sequence number.
};

/// @brief Tail fanout: live log tail to HQ and Configuration (§7.1).
class TailFanout
{
  public:
    /// @brief One subscriber's line callback.
    using Subscriber = std::function<void(const std::string& json_line)>;
    /// @brief Subscribe; returns a subscription id for unsubscribe().
    /// @param s Line callback.
    /// @return A subscription id for unsubscribe().
    int subscribe(Subscriber s);
    /// @brief Cancel a subscription.
    /// @param id Subscription to cancel.
    void unsubscribe(int id);
    /// @brief Publish one line to every subscriber (bounded per-subscriber queue).
    /// @param json_line Line to publish.
    void publish(const std::string& json_line);

  private:
    /// @brief One subscriber with its pending queue.
    struct Sub
    {
        int id;                          ///< Subscription id.
        Subscriber fn;                   ///< Line callback.
        std::deque<std::string> pending; ///< Bounded per subscriber.
    };
    std::vector<Sub> subs_;    ///< Active subscribers.
    int next_id_ = 1;          ///< Subscription id generator.
    std::mutex mu_;            ///< Guards subs_.
};

} // namespace istate
} // namespace instr