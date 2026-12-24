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
 * @file daemons/istate/test/test_log_tail.cpp
 * @brief live log readers: filter, limits, and one writer whatever the producers do (REQ §7.7, §12)
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include <gtest/gtest.h>

#include <atomic>
#include <thread>

#include "instr/istate/log_tail.h"
#include "instr/istate/northbound.h"

using namespace instr;
using namespace instr::istate;

namespace
{
/// @brief Everything a tail writes once its time is over.
std::vector<TailedLine> drain(LogTail& t, ManualTimeSource& ts)
{
    std::vector<TailedLine> out;
    ts.mono += 100ull * 1'000'000'000;
    t.run([&](const TailedLine& l) { out.push_back(l); return true; }, [] { return false; });
    return out;
}
} // namespace

/// @brief Source, severity and start time are honoured, and the severity survives.
TEST(LogTail, Filters)
{
    ManualTimeSource ts;
    LogTail t({{"app", "kernel"}, 1, 50, 0, 1}, ts);
    t.offer({60, "app", 0, "info"});
    t.offer({60, "app", 1, "warning"});
    t.offer({60, "other", 4, "elsewhere"});
    t.offer({49, "app", 4, "too old"});
    t.offer({50, "kernel", 4, "critical"});
    const auto got = drain(t, ts);
    ASSERT_EQ(got.size(), 2u);
    EXPECT_EQ(got[0].message, "warning");
    EXPECT_EQ(got[0].severity, 1);
    EXPECT_EQ(got[1].message, "critical");
    EXPECT_EQ(got[1].severity, 4);
}

/// @brief Lines beyond the rate, or beyond what a slow reader can have waiting, are counted and reported.
TEST(LogTail, LimitsAreReported)
{
    ManualTimeSource ts;
    ts.mono = 5'000'000'000;
    LogTail t({{}, 0, 0, 3, 1}, ts);
    for (int i = 0; i < 10; ++i) t.offer({1, "app", 0, std::to_string(i)});
    auto got = drain(t, ts);
    ASSERT_EQ(got.size(), 4u);
    EXPECT_EQ(got[3].source, "istate");
    EXPECT_EQ(got[3].message, "7 log lines left out");

    LogTail slow({{}, 0, 0, 0, 1}, ts);
    for (int i = 0; i < 1500; ++i) slow.offer({1, "app", 0, "x"});
    got = drain(slow, ts);
    ASSERT_EQ(got.size(), 1001u);
    EXPECT_EQ(got.back().message, "500 log lines left out");
}

/// @brief Unknown levels are refused rather than ignored.
TEST(LogTail, Levels)
{
    EXPECT_EQ(*severity_of_level(""), 0);
    EXPECT_EQ(*severity_of_level("DEBUG"), 0);
    EXPECT_LT(*severity_of_level("WARNING"), *severity_of_level("ERROR"));
    EXPECT_FALSE(severity_of_level("LOUD").ok());
}

/// @brief Many producers, one writer. Run by the thread sanitizer: `written` has no lock on purpose.
TEST(LogTail, OnlyOneThreadWrites)
{
    SystemTimeSource ts;
    TailFanout fan;
    LogTail t(TailWanted{}, ts);
    const int sub = fan.subscribe([&](const std::string& s) { t.offer({ts.mono_ns(), "app", 0, s}); });
    size_t written = 0;
    std::atomic<bool> gone{false};
    std::atomic<size_t> seen{0};
    std::thread::id writer;
    std::thread reader([&] {
        t.run(
            [&](const TailedLine&) {
                writer = std::this_thread::get_id();
                seen = ++written;
                return true;
            },
            [&] { return gone.load(); });
    });
    const auto expected = reader.get_id();
    std::vector<std::thread> producers;
    for (int p = 0; p < 4; ++p)
        producers.emplace_back([&] {
            for (int i = 0; i < 200; ++i) fan.publish("line");
        });
    for (auto& p : producers) p.join();
    for (int i = 0; i < 500 && seen < 800; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    fan.unsubscribe(sub);
    gone = true;
    reader.join();
    EXPECT_EQ(written, 800u);
    EXPECT_EQ(writer, expected);
}
