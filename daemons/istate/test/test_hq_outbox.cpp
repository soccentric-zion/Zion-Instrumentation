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
 * @file daemons/istate/test/test_hq_outbox.cpp
 * @brief HQ outbox: what each daemon report becomes on the AgentLink stream.
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include <gtest/gtest.h>

#include "instr/istate/hq_outbox.h"

using namespace instr;
using namespace instr::istate;
namespace agent = zionhq::agent;

namespace
{

/// @brief An outbox on a simulated disk, ten seconds after boot.
struct Bench
{
    SimulatedFileSystem fs;
    ManualTimeSource ts;
    MemorySink sink;
    Logger log{sink, ts};
    HqOutbox box;

    explicit Bench(uint64_t max_bytes = 1024 * 1024) : box(fs, ts, log, config(max_bytes))
    {
        ts.mono = 10'000'000'000ull;
        ts.wall = 1'800'000'000'000'000'000ll;
        EXPECT_TRUE(box.open().ok());
        box.set_paired(true);
    }
    static HqSpoolConfig config(uint64_t max_bytes)
    {
        HqSpoolConfig c;
        c.dir = "/pst/state/istate/hq-spool";
        c.max_bytes = max_bytes;
        c.segment_bytes = 4096;
        return c;
    }
    std::vector<HqOutbox::Outgoing> all()
    {
        return box.read(0, 10000, 100'000'000);
    }
};

std::string batch(int samples)
{
    std::string out = "{\"mono_ns\":9000000000,\"health\":{\"score\":87.5,\"factors\":{\"cpu\":-2.5}},\"samples\":[";
    for (int i = 0; i < samples; ++i) out += std::string(i ? "," : "") + "{\"metric\":\"cpu.load\",\"value\":" + std::to_string(i) + ",\"mono_ns\":8000000000,\"tags\":{\"core\":\"1\"}}";
    return out + "]}";
}

} // namespace

TEST(HqOutbox, TelemetryBecomesBoundedSampleBatches)
{
    Bench b;
    b.box.telemetry(batch(1200));
    auto out = b.all();
    ASSERT_EQ(out.size(), 3u);
    int total = 0;
    for (const auto& o : out)
    {
        EXPECT_LE(o.frame.telemetry_batch().samples_size(), 500);
        total += o.frame.telemetry_batch().samples_size();
        EXPECT_EQ(o.frame.seq(), o.seq);
        EXPECT_EQ(o.frame.spool_epoch(), b.box.spool().epoch());
    }
    EXPECT_EQ(total, 1200);
    const auto& s = out[0].frame.telemetry_batch().samples(1);
    EXPECT_EQ(s.metric(), "cpu.load");
    EXPECT_EQ(s.value(), 1);
    EXPECT_EQ(s.tags().at("core"), "1");
    EXPECT_EQ(s.recorded_at_unix_ms(), 1'800'000'000'000 - 2000); // two seconds before now

    auto health = b.box.take_health();
    ASSERT_TRUE(health.has_value());
    EXPECT_EQ(health->score(), 87.5);
    EXPECT_EQ(health->factors().at("cpu"), -2.5);
    EXPECT_FALSE(b.box.take_health().has_value());
}

TEST(HqOutbox, UnpairedDeviceKeepsFaultsButNoTelemetry)
{
    Bench b;
    b.box.set_paired(false);
    b.box.telemetry(batch(3));
    b.box.hardware_health("{\"device\":\"eeprom\",\"state\":\"HEALTH_FAIL\"}", 0);
    b.box.fault("{\"rule\":\"flt_ecc_event\",\"severity\":3,\"raw_line\":\"EDAC\"}", 0);
    b.box.event("boot", "istate", "{}");
    auto out = b.all();
    ASSERT_EQ(out.size(), 2u);
    EXPECT_TRUE(out[0].frame.has_fault_event());
    EXPECT_TRUE(out[1].frame.has_event_batch());
}

TEST(HqOutbox, FaultsAlarmsAndHardwareChecks)
{
    Bench b;
    b.box.fault("{\"rule\":\"flt_ecc_event\",\"severity\":3,\"raw_line\":\"EDAC MC0: 1 UE\"}", 4'000'000'000ull);
    b.box.alarm("{\"alarm_id\":1611726849,\"action\":\"raise\",\"severity\":4,\"owner\":\"monitord\",\"additional_text\":\"hot\"}", 0);
    b.box.alarm("{\"alarm_id\":271908865,\"action\":\"raise\",\"severity\":2,\"owner\":\"monitord\",\"additional_text\":\"82 C\"}", 0);
    b.box.alarm("{\"alarm_id\":271908865,\"action\":\"snapshot_request\",\"severity\":4}", 0);
    b.box.alarm("{\"alarm_id\":271908865,\"action\":\"clear\",\"severity\":2,\"owner\":\"monitord\"}", 0);
    b.box.hardware_health("{\"device\":\"eeprom\",\"check\":\"quick\",\"state\":\"HEALTH_NOT_PRESENT\"}", 0);
    auto out = b.all();
    ASSERT_EQ(out.size(), 5u);
    const auto& f = out[0].frame.fault_event();
    EXPECT_EQ(f.code(), "flt_ecc_event");
    EXPECT_EQ(f.severity(), agent::FaultEvent::CRITICAL);
    EXPECT_EQ(f.message(), "EDAC MC0: 1 UE");
    EXPECT_EQ(f.at_unix_ms(), 1'800'000'000'000 - 6000);
    EXPECT_EQ(out[1].frame.alarm_event().name(), ""); // declared by an application, not in the catalog
    EXPECT_EQ(out[1].frame.alarm_event().severity(), "critical");
    const auto& raised = out[2].frame.alarm_event();
    EXPECT_EQ(raised.name(), "mond_thermal_high");
    EXPECT_EQ(raised.severity(), "minor");
    EXPECT_TRUE(raised.active());
    EXPECT_EQ(raised.text(), "82 C");
    EXPECT_FALSE(out[3].frame.alarm_event().active());
    EXPECT_EQ(out[3].frame.alarm_event().severity(), "cleared");
    const auto& hw = out[4].frame.telemetry_batch().samples(0);
    EXPECT_EQ(hw.metric(), "hardware.health");
    EXPECT_EQ(hw.value(), 3);
    EXPECT_EQ(hw.tags().at("device"), "eeprom");
}

/// @brief One bad byte in a kernel line would make HQ drop the stream, and the frame would come back forever.
TEST(HqOutbox, TextIsAlwaysValidUtf8)
{
    EXPECT_EQ(utf8_clean("plain \xC3\xA9 \xE2\x82\xAC \xF0\x9F\x98\x80"), "plain \xC3\xA9 \xE2\x82\xAC \xF0\x9F\x98\x80");
    const std::string bad = "\xEF\xBF\xBD";
    EXPECT_EQ(utf8_clean("a\xFF"), "a" + bad);
    EXPECT_EQ(utf8_clean("\xC0\x80"), bad + bad);         // overlong
    EXPECT_EQ(utf8_clean("\xED\xA0\x80"), bad + bad + bad); // surrogate
    EXPECT_EQ(utf8_clean("x\xE2\x82"), "x" + bad + bad);  // cut short
    Bench b;
    b.box.fault("{\"rule\":\"r\",\"severity\":1,\"raw_line\":\"usb \xFE\xED\"}", 0);
    auto out = b.all();
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].frame.fault_event().message(), "usb " + bad + bad);
}

/// @brief Without a clock battery the first frames of a boot are made in 1970.
TEST(HqOutbox, TimesAreCorrectedOnceTheClockIsSet)
{
    Bench b;
    b.ts.wall = 5'000'000'000ll;
    b.box.event("boot", "istate", "{}");
    b.ts.mono += 60'000'000'000ull;
    b.ts.wall = 1'800'000'000'000'000'000ll;
    auto out = b.all();
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].frame.event_batch().events(0).at_unix_ms(), 1'800'000'000'000 - 60'000);

    // After a reboot nobody can tell how long ago it was: the time stays as recorded.
    b.ts.bid = "next-boot";
    out = b.all();
    EXPECT_EQ(out[0].frame.event_batch().events(0).at_unix_ms(), 5000);
}

TEST(HqOutbox, LosingFaultsIsRecordedAndSaidOnce)
{
    Bench b(32 * 1024);
    std::vector<std::pair<bool, uint64_t>> calls;
    b.box.set_on_overflow([&](bool lost, uint64_t n) { calls.push_back({lost, n}); });
    const std::string line(900, 'x');
    for (int i = 0; i < 100; ++i) b.box.fault("{\"rule\":\"r\",\"severity\":3,\"raw_line\":\"" + line + "\"}", 0);
    ASSERT_EQ(calls.size(), 1u);
    EXPECT_TRUE(calls[0].first);
    b.box.ack(b.box.spool().epoch(), b.box.spool().last_seq());
    ASSERT_EQ(calls.size(), 2u);
    EXPECT_FALSE(calls[1].first);
    const auto dropped = b.box.spool().dropped();
    EXPECT_EQ(calls[1].second, dropped[1] + dropped[2]);
    auto out = b.all();
    ASSERT_EQ(out.size(), 1u);
    EXPECT_NE(out[0].frame.event_batch().events(0).detail_json().find("frames_lost"), std::string::npos);
}

TEST(HqOutbox, LongDetailIsLeftOutNotCut)
{
    Bench b;
    b.box.event("audit", "ui", "{\"blob\":\"" + std::string(100'000, 'x') + "\"}");
    auto out = b.all();
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].frame.event_batch().events(0).detail_json(), "{\"detail_omitted_bytes\":100011}");
}
