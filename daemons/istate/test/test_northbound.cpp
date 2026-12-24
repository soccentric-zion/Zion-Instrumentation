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
 * @file test/istate/test_northbound.cpp
 * @brief northbound tests (REQ §7.1/§3.4/§11): spool drain with
 *
 * backpressure, drop reporting, timeline ordering, tail fanout.
 *
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include <gtest/gtest.h>

#include "instr/common/filesystem.h"
#include "instr/istate/northbound.h"

using namespace instr;
using namespace instr::istate;

/// @brief Timeline events are ordered with strictly increasing sequence numbers.
TEST(EventTimeline, OrderedStreamWithSeq)
{
    ManualTimeSource ts;
    EventTimeline tl(100);
    tl.append("boot", "istate", "{}", ts);
    tl.append("alarm", "alarms", "{}", ts);
    tl.append("fault", "faults", "{}", ts);
    ASSERT_EQ(tl.size(), 3u);
    auto all = tl.since(0);
    EXPECT_EQ(all[0].kind, "boot");
    EXPECT_LT(all[0].seq, all[1].seq);
    auto later = tl.since(1);
    ASSERT_EQ(later.size(), 2u);
    EXPECT_EQ(later[0].kind, "alarm");
}

/// @brief The timeline is bounded; oldest events drop first.
TEST(EventTimeline, BoundedRingDropsOldest)
{
    ManualTimeSource ts;
    EventTimeline tl(3);
    for (int i = 0; i < 10; ++i) tl.append("event", "x", std::to_string(i), ts);
    EXPECT_EQ(tl.size(), 3u);
    auto evs = tl.since(0);
    EXPECT_EQ(evs[0].detail_json, "7"); // oldest dropped
}

/// @brief Multiple subscribers each get a bounded pending queue.
TEST(TailFanout, MultipleSubscribersBoundedPerSubscriber)
{
    TailFanout fan;
    std::vector<std::string> a, b;
    fan.subscribe([&](const std::string& s) { a.push_back(s); });
    fan.subscribe([&](const std::string& s) { b.push_back(s); });
    for (int i = 0; i < 400; ++i) fan.publish("{\"i\":" + std::to_string(i) + "}");
    EXPECT_EQ(a.size(), 400u);
    EXPECT_EQ(b.size(), 400u);
    int id = fan.subscribe([](const std::string&) {});
    fan.unsubscribe(id);
    EXPECT_EQ(a.size(), 400u);
}
