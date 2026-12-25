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
 * @file test/integration/slow_disk.cpp
 * @brief While a system update keeps the card busy a file operation takes the better part of a second: calls that only look must not wait for one (REQ §7.1, §7.9)
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include <gtest/gtest.h>
#include <sys/resource.h>

#include "../support/update_stack.h"
#include "instr/common/atomic_file.h"
#include "instr/istate/hq_client.h"

using namespace instr;
using namespace instr_test;

namespace
{
constexpr int kDiskMs = 700;        ///< One file operation.
constexpr int kLimitMs = 500;       ///< Longest answer: less than a single operation.

/// @brief istate, the ota spoke and an HQ link that has a pairing but no HQ.
struct SlowDisk : ::testing::Test
{
    TempDir dir;
    FakeOtaAgent device{dir.path + "/agent.sock"};
    UpdateStack s{device.target()};
    std::unique_ptr<istate::HqClient> hq;
    std::atomic<bool> done{false};
    std::vector<std::thread> threads;

    void SetUp() override
    {
        JValue o = JValue::object();
        o.set("endpoint", JValue("127.0.0.1:1"));
        o.set("device_id", JValue("d"));
        o.set("credential", JValue("c"));
        s.fs.mkdirs(s.pst() + "/system/istate");
        ASSERT_TRUE(AtomicFile::write_protected(s.fs, s.pst() + "/system/istate/hq-link.yaml", o.dump()).ok());
        hq = std::make_unique<istate::HqClient>(*s.core);
    }
    void TearDown() override
    {
        s.fs.delay_ms = 0;
        done = true;
        for (auto& t : threads) t.join();
        hq.reset();
    }
    /// @brief Do something over and over until the test ends.
    void busy(std::function<void(int)> f)
    {
        threads.emplace_back([this, f] {
            for (int i = 1; !done; ++i) f(i);
        });
    }
    /// @brief Longest time a call takes, repeated for some seconds.
    std::map<std::string, int> longest(const std::map<std::string, std::function<bool()>>& calls, int seconds)
    {
        using Clock = std::chrono::steady_clock;
        std::mutex mu;
        std::map<std::string, int> out;
        std::vector<std::thread> readers;
        const auto until = Clock::now() + std::chrono::seconds(seconds);
        for (const auto& c : calls)
            readers.emplace_back([&, c] {
                int worst = 0;
                while (Clock::now() < until)
                {
                    const auto t = Clock::now();
                    EXPECT_TRUE(c.second()) << c.first;
                    worst = std::max(worst, int(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t).count()));
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                }
                std::lock_guard<std::mutex> lk(mu);
                out[c.first] = worst;
            });
        for (auto& t : readers) t.join();
        for (const auto& kv : out) std::printf("  %-16s %5d ms\n", kv.first.c_str(), kv.second);
        return out;
    }
    template <class Request, class Reply> std::function<bool()> call(grpc::Status (istate::ConfigurationApi::Stub::*rpc)(grpc::ClientContext*, const Request&, Reply*), Request q = {})
    {
        return [this, rpc, q] {
            grpc::ClientContext c;
            Reply r;
            return (s.api.get()->*rpc)(&c, q, &r).ok();
        };
    }
};
} // namespace

/// @brief With nothing to do the daemons sleep: on a busy board every thread that wakes up stands in the way of an answer.
TEST_F(SlowDisk, IdleMeansAsleep)
{
    std::this_thread::sleep_for(std::chrono::seconds(1));
    rusage before{}, after{};
    ::getrusage(RUSAGE_SELF, &before);
    std::this_thread::sleep_for(std::chrono::seconds(5));
    ::getrusage(RUSAGE_SELF, &after);
    const double per_s = double(after.ru_nvcsw - before.ru_nvcsw) / 5;
    std::printf("  %.1f wake-ups per second\n", per_s);
#ifdef __SANITIZE_THREAD__
    constexpr double kOwn = 10; // the sanitizer's own thread
#else
    constexpr double kOwn = 0;
#endif
    EXPECT_LT(per_s, 15 + kOwn); // it was 25 while each side of a channel looked ten times a second
}

/// @brief Everything that writes is writing; whoever only asks gets an answer at once.
TEST_F(SlowDisk, ReadersDoNotWaitForWriters)
{
    auto staged = s.upload(fake_package("2.0.0", 100000));
    ASSERT_TRUE(staged.ok()) << staged.error();
    s.core->outbox().set_paired(true);
    s.fs.delay_ms = kDiskMs;
    auto& core = *s.core;
    busy([&](int i) { // an operator saves settings
        istate::SetConfigRequest q;
        q.set_daemon("backup");
        q.set_yaml(i % 2 ? "enabled: false\n" : "enabled: true\n");
        q.set_origin(common::ORIGIN_LOCAL);
        q.set_force(true);
        grpc::ClientContext c;
        istate::SetConfigReply r;
        (void)s.api->SetConfig(&c, q, &r);
    });
    busy([&](int i) { // audited actions
        core.audit().append("a", "b", "c", std::to_string(i), core.clock());
        EXPECT_TRUE(core.audit().persist().ok());
    });
    busy([&](int) { core.timeline().append("power", "tester", "{}", core.clock()); });
    busy([&](int) { core.outbox().telemetry("{\"samples\":[{\"metric\":\"m\",\"value\":1}]}"); });
    busy([&](int) { // progress of the install, over the ota channel
        s.spoke->send_event({"writing-rootfs", 0.5, "x", "1", "2"});
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
    });
    busy([&](int) { // HQ's part
        core.outbox().ack(core.outbox().spool().epoch(), core.outbox().spool().last_seq());
        hq->config().reset(); // stores the revision with the pairing
    });
    busy([&](int) { // the ota daemon's own file, and commands before the question
        (void)s.action("cancel");
        (void)s.ota->discard(std::string(32, 'a'));
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(300));

    istate::GetConfigRequest which;
    which.set_daemon("backup");
    using Api = istate::ConfigurationApi::Stub;
    const auto took = longest(
        {
            {"GetConfig", call(&Api::GetConfig, which)},
            {"GetSystemInfo", call<istate::SystemInfoRequest>(&Api::GetSystemInfo)},
            {"ListSpokes", call<istate::ListSpokesRequest>(&Api::ListSpokes)},
            {"GetHqLink", call<istate::HqLinkRequest>(&Api::GetHqLink)},
            {"Budgets", call<istate::BudgetsRequest>(&Api::Budgets)},
            {"GetUpdateStatus", [&] { return s.status().available(); }},
            {"events", [&] { return !core.timeline().events().empty(); }},
            {"audit", [&] { return !core.audit().entries().empty(); }},
        },
        15);
    EXPECT_GT(s.fs.slowed, 50u);
    for (const auto& kv : took) EXPECT_LT(kv.second, kLimitMs) << kv.first;
}

/// @brief A command that takes long does not hold up the question behind it.
TEST_F(SlowDisk, StatusDoesNotQueueBehindACommand)
{
    device.discard_ms = 3000;
    busy([&](int) { (void)s.action("discard", std::string(32, 'a')); });
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    const auto took = longest({{"GetUpdateStatus", [&] { return s.status().available(); }}}, 4);
    EXPECT_LT(took.at("GetUpdateStatus"), kLimitMs);
}

/// @brief An answer from memory is what the disk holds: a change that was not stored is not shown.
TEST_F(SlowDisk, MemoryAgreesWithTheDisk)
{
    auto& core = *s.core;
    const auto set = [&](const char* yaml) { return core.config_service().set("backup", yaml, Origin::Local, true).ok; };
    const auto in_force = [&] { return core.config_service().get("backup")->to_yaml(); };
    ASSERT_TRUE(set("enabled: false\n"));
    EXPECT_EQ(in_force(), core.pst().load_config("backup")->to_yaml());
    const std::string before = in_force();
    s.fs.full = true;
    EXPECT_FALSE(set("enabled: true\n"));
    s.fs.full = false;
    EXPECT_EQ(in_force(), before);
    EXPECT_EQ(in_force(), core.pst().load_config("backup")->to_yaml());
    // Not shown while it is on its way to the disk, and on the disk once set() answers.
    s.fs.delay_ms = 50;
    std::atomic<bool> stored{false};
    std::thread writer([&] {
        EXPECT_TRUE(set("enabled: true\n"));
        stored = true;
    });
    std::string seen;
    do seen = in_force();
    while (seen == before && !stored);
    NativeFileSystem disk;
    istate::BudgetManager none(disk, s.pst());
    EXPECT_NE(seen, before);
    EXPECT_EQ(istate::PstStore(disk, s.pst(), none).load_config("backup")->to_yaml(), seen);
    writer.join();
}
