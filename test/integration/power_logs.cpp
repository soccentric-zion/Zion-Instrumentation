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
 * @file test/integration/power_logs.cpp
 * @brief ConfigurationApi over its real socket: power and the live log (REQ §3.3, §7.7)
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <thread>

#include "../support/fake_ota_agent.h"
#include "../support/update_stack.h"

using namespace instr;
using namespace instr_test;

namespace
{
struct Api : ::testing::Test
{
    TempDir dir;
    FakeOtaAgent device{dir.path + "/agent.sock"};
    UpdateStack s{device.target()};

    common::Ack power(const std::string& action)
    {
        grpc::ClientContext c;
        istate::PowerRequest q;
        q.set_action(action);
        q.set_actor("alice");
        common::Ack a;
        EXPECT_TRUE(s.api->Power(&c, q, &a).ok());
        return a;
    }
    size_t started(const std::string& unit)
    {
        const auto& u = s.plat.started_units();
        return size_t(std::count(u.begin(), u.end(), unit));
    }
    /// @brief One line as logmanager sends it.
    void log(const std::string& source, common::Severity level, const std::string& text)
    {
        JValue o = JValue::object();
        o.set("source", JValue(source));
        o.set("level", JValue(double(level)));
        o.set("message", JValue(text));
        o.set("mono_ns", JValue(1000.0));
        s.core->tail_fanout().publish(o.dump());
    }
};
} // namespace

/// @brief Reboot and power-off go to systemd and into the audit log; anything else is refused.
TEST_F(Api, Power)
{
    ASSERT_TRUE(power("reboot").ok());
    EXPECT_EQ(started("reboot.target"), 1u);
    ASSERT_TRUE(power("poweroff").ok());
    EXPECT_EQ(started("poweroff.target"), 1u);
    EXPECT_FALSE(power("halt").ok());
    EXPECT_FALSE(power("").ok());
    const auto last = s.core->audit().entries().back(); // a copy: entries() returns one
    EXPECT_EQ(last.actor, "alice");
    EXPECT_EQ(last.action, "power");
    EXPECT_NE(last.detail_json.find("poweroff"), std::string::npos);

    s.plat.fail_unit_start(true); // polkit says no
    auto r = power("reboot");
    EXPECT_FALSE(r.ok());
    EXPECT_FALSE(r.message().empty());
    EXPECT_NE(s.core->audit().entries().back().detail_json.find("false"), std::string::npos);
}

/// @brief No restart while a slot is being written; without an OTA agent it still works.
TEST_F(Api, PowerWaitsForAnInstall)
{
    auto up = s.upload(fake_package("2.0.0", 5000));
    ASSERT_TRUE(up.ok()) << up.error();
    {
        std::lock_guard<std::mutex> lk(device.mu);
        device.hold_install = true;
    }
    ASSERT_TRUE(s.action("install", up.package_id()).ok());
    auto r = power("reboot");
    EXPECT_FALSE(r.ok());
    EXPECT_NE(r.message().find("installed"), std::string::npos) << r.message();
    EXPECT_EQ(started("reboot.target"), 0u);
    device.stop();
    EXPECT_TRUE(power("reboot").ok());
}

/// @brief The stream honours the filter, carries the severity, holds under load and ends by itself.
TEST_F(Api, StreamLogs)
{
    std::atomic<bool> stop{false};
    std::vector<std::thread> producers;
    for (int p = 0; p < 3; ++p)
        producers.emplace_back([&] {
            while (!stop)
            {
                log("app", common::SEV_INFO, "noise");
                log("kernel", common::SEV_CRITICAL, "elsewhere");
                log("app", common::SEV_MAJOR, "failed");
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        });
    grpc::ClientContext c;
    istate::TailSpec q;
    q.add_sources("app");
    q.set_min_level("WARNING");
    auto rd = s.api->StreamLogs(&c, q);
    logmanager::TailLine l;
    for (int i = 0; i < 300 && rd->Read(&l); ++i)
    {
        ASSERT_EQ(l.source(), "app");
        ASSERT_EQ(l.message(), "failed");
        ASSERT_EQ(l.level(), common::SEV_MAJOR);
        ASSERT_EQ(l.ts().mono_ns(), 1000u);
    }
    EXPECT_EQ(l.message(), "failed");
    c.TryCancel();
    EXPECT_FALSE(rd->Finish().ok());
    stop = true;
    for (auto& p : producers) p.join();

    grpc::ClientContext c2;
    q.set_min_level("LOUD");
    auto bad = s.api->StreamLogs(&c2, q);
    EXPECT_FALSE(bad->Read(&l));
    EXPECT_EQ(bad->Finish().error_code(), grpc::StatusCode::INVALID_ARGUMENT);
}
