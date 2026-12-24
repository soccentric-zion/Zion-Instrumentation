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
 * @file daemons/istate/src/northbound.cpp
 * @brief Event timeline and live log tail fanout implementation (REQ §7.1).
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include "instr/istate/northbound.h"

#include "instr/istate/pst.h"

namespace instr
{
/// @brief istate: /pst owner, spoke orchestrator and HQ northbound bridge (R4, §7.1).
namespace istate
{

// ---------------- EventTimeline ----------------

/// @brief Append a stamped event, evicting past the bound.
/// @param kind Event kind.
/// @param actor Who produced it.
/// @param detail_json Event detail.
/// @param ts Clock for stamping.
void EventTimeline::append(const std::string& kind, const std::string& actor, const std::string& detail_json, TimeSource& ts)
{
    TimelineRecord ev;
    ev.ts.mono_ns = ts.mono_ns();
    ev.ts.boot_id = ts.boot_id();
    ev.ts.wall_ns = ts.wall_ns();
    ev.ts.seq = ts.next_seq();
    ev.ts.wall_valid = true;
    ev.kind = kind;
    ev.actor = actor;
    ev.detail_json = detail_json;
    std::function<void(const TimelineRecord&)> listener;
    {
        std::lock_guard<std::mutex> lk(mu_);
        ev.seq = next_seq_++;
        events_.push_back(ev);
        while (events_.size() > max_events_) events_.pop_front();
        listener = listener_;
    }
    if (listener) listener(ev);
}

/// @brief Events after a sequence number.
/// @param s Line callback.
/// @param seq Sequence to query after.
/// @return A subscription id.
std::vector<TimelineRecord> EventTimeline::since(uint64_t seq) const
{
    std::vector<TimelineRecord> out;
    std::lock_guard<std::mutex> lk(mu_);
    for (const auto& e : events_)
        if (e.seq > seq) out.push_back(e);
    return out;
}

// ---------------- TailFanout ----------------

/// @brief Subscribe to the live tail.
/// @param s Line callback.
/// @return A subscription id.
int TailFanout::subscribe(Subscriber s)
{
    std::lock_guard<std::mutex> lk(mu_);
    int id = next_id_++;
    Sub sub;
    sub.id = id;
    sub.fn = std::move(s);
    subs_.push_back(std::move(sub));
    return id;
}

/// @brief Cancel a subscription.
/// @param id Subscription to cancel.
void TailFanout::unsubscribe(int id)
{
    std::lock_guard<std::mutex> lk(mu_);
    for (auto it = subs_.begin(); it != subs_.end(); ++it)
        if (it->id == id)
        {
            subs_.erase(it);
            break;
        }
}

/// @brief Publish a line to all subscribers.
/// @param json_line Line to publish.
void TailFanout::publish(const std::string& json_line)
{
    std::lock_guard<std::mutex> lk(mu_);
    for (auto& sub : subs_)
    {
        sub.pending.push_back(json_line);
        // Bounded per subscriber: drop oldest lines when the slow consumer lags.
        while (sub.pending.size() > 256) sub.pending.pop_front();
        if (sub.fn) sub.fn(json_line);
    }
}

} // namespace istate
} // namespace instr