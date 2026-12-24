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
 * @file daemons/istate/test/test_hq_spool.cpp
 * @brief HQ spool: numbering, acks, restarts, torn writes and the order in which frames are dropped.
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include <gtest/gtest.h>

#include <map>

#include "instr/istate/hq_spool.h"

using namespace instr;
using namespace instr::istate;

namespace
{

const std::string kDir = "/pst/state/istate/spool";

HqSpoolConfig config(uint64_t max = 64 * 1024, uint64_t segment = 4 * 1024)
{
    HqSpoolConfig c;
    c.dir = kDir;
    c.max_bytes = max;
    c.segment_bytes = segment;
    return c;
}

Stamp now()
{
    Stamp s;
    s.mono_ns = 5;
    s.wall_ns = 1'800'000'000'000'000'000ll;
    s.boot_id = "boot-1";
    return s;
}

uint64_t add(HqSpool& s, SpoolClass c, const std::string& payload)
{
    auto r = s.append(c, payload, now());
    EXPECT_TRUE(r.ok()) << r.error.str();
    return r.ok() ? (*r).seq : 0;
}

/// @brief Everything waiting, read in small batches as the link does.
std::map<uint64_t, std::string> drain(HqSpool& s)
{
    std::map<uint64_t, std::string> out;
    uint64_t after = 0;
    while (true)
    {
        auto batch = s.read(after, 7, 2000);
        if (batch.empty()) return out;
        for (const auto& e : batch)
        {
            EXPECT_GT(e.seq, after) << "out of order";
            after = e.seq;
            out[e.seq] = e.payload;
        }
    }
}

std::vector<std::string> files(SimulatedFileSystem& fs, const std::string& prefix)
{
    std::vector<std::string> out;
    auto names = fs.list_dir(kDir);
    if (names.ok())
        for (const auto& n : *names)
            if (n.rfind(prefix, 0) == 0) out.push_back(kDir + "/" + n);
    return out;
}

} // namespace

TEST(HqSpool, NumbersAreConsecutiveAcrossClassesAndRestarts)
{
    SimulatedFileSystem fs;
    std::string epoch;
    {
        HqSpool s(fs, config());
        ASSERT_TRUE(s.open().ok());
        epoch = s.epoch();
        EXPECT_EQ(epoch.size(), 32u);
        EXPECT_EQ(add(s, SpoolClass::Telemetry, "t1"), 1u);
        EXPECT_EQ(add(s, SpoolClass::Fault, "f1"), 2u);
        EXPECT_EQ(add(s, SpoolClass::Telemetry, "t2"), 3u);
    }
    HqSpool s(fs, config());
    ASSERT_TRUE(s.open().ok());
    EXPECT_EQ(s.epoch(), epoch);
    EXPECT_EQ(add(s, SpoolClass::Alarm, "a1"), 4u);
    EXPECT_EQ(drain(s), (std::map<uint64_t, std::string>{{1, "t1"}, {2, "f1"}, {3, "t2"}, {4, "a1"}}));
    auto e = s.read(0, 1, 1000);
    EXPECT_EQ(e[0].mono_ns, 5u);
    EXPECT_EQ(e[0].wall_ns, now().wall_ns);
    EXPECT_EQ(e[0].boot, HqSpool::boot_tag("boot-1"));
}

TEST(HqSpool, OnlyAnAckRemovesFrames)
{
    SimulatedFileSystem fs;
    HqSpool s(fs, config());
    ASSERT_TRUE(s.open().ok());
    for (int i = 1; i <= 10; ++i) add(s, i % 2 ? SpoolClass::Telemetry : SpoolClass::Event, std::to_string(i));
    EXPECT_EQ(drain(s).size(), 10u);
    EXPECT_EQ(s.pending(), 10u);
    EXPECT_TRUE(s.ack("another epoch", 10).ok());
    EXPECT_EQ(s.pending(), 10u);
    EXPECT_FALSE(s.ack(s.epoch(), 11).ok()); // never sent
    EXPECT_EQ(s.pending(), 10u);
    EXPECT_TRUE(s.ack(s.epoch(), 7).ok());
    EXPECT_TRUE(s.ack(s.epoch(), 3).ok()); // late duplicate
    EXPECT_EQ(s.pending(), 3u);
    EXPECT_EQ(drain(s).begin()->first, 8u);
}

/// @brief A number HQ has acknowledged is never given to another frame, or HQ would discard it as a repeat.
TEST(HqSpool, AcknowledgedNumbersAreNeverReused)
{
    SimulatedFileSystem fs;
    uint64_t last = 0;
    for (int boot = 0; boot < 5; ++boot)
    {
        HqSpool s(fs, config());
        ASSERT_TRUE(s.open().ok());
        EXPECT_GE(s.last_seq(), last);
        for (int i = 0; i < 200; ++i)
        {
            const uint64_t seq = add(s, SpoolClass::Telemetry, std::string(100, 'x'));
            EXPECT_GT(seq, last);
            last = seq;
            ASSERT_TRUE(s.ack(s.epoch(), seq).ok());
        }
        // No flush(): power is cut here.
    }
}

TEST(HqSpool, FlushSavesTheAckedMark)
{
    SimulatedFileSystem fs;
    {
        HqSpool s(fs, config());
        ASSERT_TRUE(s.open().ok());
        for (int i = 0; i < 5; ++i) add(s, SpoolClass::Event, "e");
        ASSERT_TRUE(s.ack(s.epoch(), 4).ok());
        ASSERT_TRUE(s.flush().ok());
    }
    HqSpool s(fs, config());
    ASSERT_TRUE(s.open().ok());
    EXPECT_EQ(s.pending(), 1u);
}

/// @brief Cut the newest file at every length: earlier frames survive and the spool keeps working.
TEST(HqSpool, SurvivesAWriteTornAtAnyByte)
{
    SimulatedFileSystem whole;
    {
        HqSpool s(whole, config());
        ASSERT_TRUE(s.open().ok());
        add(s, SpoolClass::Fault, "first");
        add(s, SpoolClass::Fault, "second, about to be torn");
    }
    const std::string path = files(whole, "p-").at(0);
    const std::string content = *whole.read(path);
    const size_t first_end = content.size() - 48 - std::string("second, about to be torn").size();
    for (size_t cut = 0; cut < content.size(); ++cut)
    {
        SimulatedFileSystem fs = whole;
        ASSERT_TRUE(fs.write(path, content.substr(0, cut)).ok());
        HqSpool s(fs, config());
        ASSERT_TRUE(s.open().ok()) << cut;
        add(s, SpoolClass::Fault, "after");
        auto got = drain(s);
        EXPECT_EQ(got.size(), cut >= first_end ? 2u : 1u) << cut;
        EXPECT_EQ(got.rbegin()->second, "after") << cut;
        if (cut >= first_end) { EXPECT_EQ(got.begin()->second, "first") << cut; }
    }
}

TEST(HqSpool, DamageInTheMiddleLosesOnlyTheDamagedFrame)
{
    SimulatedFileSystem fs;
    {
        HqSpool s(fs, config());
        ASSERT_TRUE(s.open().ok());
        for (const char* p : {"one", "two", "three"}) add(s, SpoolClass::Alarm, p);
    }
    const std::string path = files(fs, "p-").at(0);
    std::string content = *fs.read(path);
    content[content.find("two")] = 'X';
    ASSERT_TRUE(fs.write(path, content).ok());
    HqSpool s(fs, config());
    HqSpool::OpenReport rep;
    ASSERT_TRUE(s.open(&rep).ok());
    EXPECT_GT(rep.damaged_bytes, 0u);
    EXPECT_EQ(drain(s), (std::map<uint64_t, std::string>{{1, "one"}, {3, "three"}}));
}

TEST(HqSpool, LostStateFileStartsANewEpochAndKeepsTheFrames)
{
    SimulatedFileSystem fs;
    std::string epoch;
    {
        HqSpool s(fs, config());
        ASSERT_TRUE(s.open().ok());
        epoch = s.epoch();
        add(s, SpoolClass::Telemetry, "t");
        add(s, SpoolClass::Fault, "f");
    }
    for (const auto& f : files(fs, "state")) fs.remove(f, false);
    HqSpool s(fs, config());
    HqSpool::OpenReport rep;
    ASSERT_TRUE(s.open(&rep).ok());
    EXPECT_TRUE(rep.renumbered);
    EXPECT_NE(s.epoch(), epoch);
    EXPECT_EQ(drain(s), (std::map<uint64_t, std::string>{{3, "t"}, {4, "f"}}));
}

TEST(HqSpool, FullSpoolDropsOldestTelemetryFirst)
{
    SimulatedFileSystem fs;
    HqSpool s(fs, config(32 * 1024, 2 * 1024));
    ASSERT_TRUE(s.open().ok());
    const std::string kb(1000, 'x');
    std::vector<uint64_t> kept;
    uint64_t newest_telemetry = 0;
    for (int i = 0; i < 200; ++i)
    {
        newest_telemetry = add(s, SpoolClass::Telemetry, kb);
        if (i % 20 == 0)
            for (SpoolClass c : {SpoolClass::Event, SpoolClass::Fault, SpoolClass::Alarm}) kept.push_back(add(s, c, "keep"));
        EXPECT_LE(s.bytes(), 32u * 1024);
    }
    auto got = drain(s);
    for (uint64_t k : kept) EXPECT_EQ(got.count(k), 1u) << k;
    EXPECT_EQ(got.count(newest_telemetry), 1u);
    EXPECT_EQ(got.count(1), 0u);
    auto d = s.dropped();
    EXPECT_EQ(d[0] + got.size() - kept.size(), 200u);
    EXPECT_EQ(d[1] + d[2] + d[3] + d[4], 0u);
}

TEST(HqSpool, ProtectedFramesAreDroppedOnlyWhenNothingElseIsLeftAndItIsReported)
{
    SimulatedFileSystem fs;
    const std::string kb(1000, 'x');
    uint64_t lost = 0, total = 0;
    {
        HqSpool s(fs, config(32 * 1024, 2 * 1024));
        ASSERT_TRUE(s.open().ok());
        for (int i = 0; i < 10; ++i) add(s, SpoolClass::Telemetry, kb);
        for (int i = 0; i < 100; ++i)
        {
            auto r = s.append(SpoolClass::Fault, kb, now());
            ASSERT_TRUE(r.ok());
            if ((*r).lost_protected) { EXPECT_EQ(s.dropped()[0], 10u) << "telemetry must go first"; }
            lost += (*r).lost_protected;
            ++total;
        }
        EXPECT_GT(lost, 0u);
        EXPECT_EQ(drain(s).size(), total - lost);
        // Telemetry never displaces a fault.
        EXPECT_EQ(s.append(SpoolClass::Telemetry, kb, now()).error.code, Errc::BudgetExceeded);
        EXPECT_EQ(s.dropped()[2], lost);
    }
    HqSpool s(fs, config(32 * 1024, 2 * 1024));
    ASSERT_TRUE(s.open().ok());
    EXPECT_EQ(s.dropped()[2], lost); // the record of the loss survives a restart
    EXPECT_EQ(s.last_seq(), 10 + total);
}

TEST(HqSpool, WriteFailureIsReportedAndDoesNotReuseTheNumber)
{
    SimulatedFileSystem fs;
    HqSpool s(fs, config());
    ASSERT_TRUE(s.open().ok());
    add(s, SpoolClass::Fault, "before");
    fs.fail_writes_after(1);
    EXPECT_FALSE(s.append(SpoolClass::Fault, "lost", now()).ok());
    fs.reset_injections();
    EXPECT_GT(add(s, SpoolClass::Fault, "after"), 2u);
    EXPECT_EQ(drain(s).size(), 2u);
    EXPECT_EQ(s.dropped()[2], 1u);
}

TEST(HqSpool, ResetStartsANewEmptyEpoch)
{
    SimulatedFileSystem fs;
    HqSpool s(fs, config());
    ASSERT_TRUE(s.open().ok());
    const std::string epoch = s.epoch();
    add(s, SpoolClass::Event, "private to the old owner");
    ASSERT_TRUE(s.reset().ok());
    EXPECT_NE(s.epoch(), epoch);
    EXPECT_EQ(s.pending(), 0u);
    EXPECT_TRUE(files(fs, "p-").empty());
    EXPECT_EQ(add(s, SpoolClass::Event, "new"), 1u);
}
