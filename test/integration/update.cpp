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
 * @file test/integration/update.cpp
 * @brief OS updates end to end: Configuration API → istate → ota spoke → OTA agent, all over real sockets (REQ §7.9, §12)
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include <gtest/gtest.h>

#include "../support/update_stack.h"

using namespace instr;
using namespace instr_test;

namespace
{
/// @brief The stack on an in-process agent.
struct Update : ::testing::Test
{
    TempDir dir;
    FakeOtaAgent device{dir.path + "/agent.sock"};
    UpdateStack s{device.target()};
};
} // namespace

/// @brief Agent gone, then ota daemon gone: available=false, a reason, and no slots.
TEST_F(Update, StatusIsHonestWhenNobodyAnswers)
{
    ASSERT_TRUE(s.status().available()) << s.status().error();
    device.stop();
    auto r = s.status();
    EXPECT_FALSE(r.available());
    EXPECT_NE(r.error().find("agent unreachable"), std::string::npos) << r.error();
    EXPECT_EQ(r.slots_size(), 0);
    s.stop_spoke();
    ASSERT_TRUE(wait_until([&] { return s.status().error().find("not connected") != std::string::npos; })) << s.status().error();
    EXPECT_FALSE(s.status().available());
}

/// @brief Upload, install and reboot through the three calls.
TEST_F(Update, UploadInstallReboot)
{
    const std::string swu = fake_package("2.0.0", 1500000);
    auto r = s.upload(swu, 0, 256 * 1024);
    ASSERT_TRUE(r.ok()) << r.error();
    EXPECT_EQ(r.version(), "2.0.0");
    EXPECT_TRUE(r.signature_valid());
    EXPECT_TRUE(r.compatible());
    EXPECT_EQ(device.uploads[r.package_id()].data, swu);
    EXPECT_EQ(s.status().package_id(), r.package_id());
    EXPECT_TRUE(s.action("install", r.package_id()).ok());
    ASSERT_TRUE(wait_until([&] { return s.status().phase() == "awaiting-reboot"; }));
    auto st = s.status();
    EXPECT_EQ(st.percent(), 100u);
    EXPECT_EQ(st.slots(1).health(), "pending-boot");
    EXPECT_TRUE(st.slots(1).next_boot());
    EXPECT_TRUE(s.action("reboot").ok());
    EXPECT_EQ(device.reboots, 1);
}

/// @brief The browser goes away in the middle; sending the file again only sends the rest.
TEST_F(Update, InterruptedUploadIsResumed)
{
    const std::string swu = fake_package("2.0.0", 2000000);
    auto r = s.upload(swu, 1000000);
    EXPECT_FALSE(r.ok());
    ASSERT_TRUE(wait_until([&] {
        if (s.status().phase() != "idle") return false;
        std::lock_guard<std::mutex> lk(device.mu);
        return !device.uploads.empty();
    }));
    r = s.upload(swu);
    ASSERT_TRUE(r.ok()) << r.error();
    EXPECT_GT(device.offsets.back(), 0u);
    EXPECT_EQ(device.uploads[r.package_id()].data, swu);
    // A third time nothing is sent, and the caller still gets its answer.
    const size_t calls = device.offsets.size();
    r = s.upload(swu);
    EXPECT_TRUE(r.ok()) << r.error();
    EXPECT_EQ(device.offsets.size(), calls);
}

/// @brief The ota daemon dies during an upload: the caller hears of it instead of waiting forever.
TEST_F(Update, LostSpokeEndsTheUpload)
{
    grpc::ClientContext c;
    istate::UploadUpdateReply r;
    auto w = s.api->UploadUpdate(&c, &r);
    istate::UploadUpdateChunk m;
    m.set_size_bytes(1000000);
    m.set_sha256(std::string(64, 'a'));
    w->Write(m);
    m.Clear();
    m.set_data(std::string(1000, 'x'));
    w->Write(m);
    ASSERT_TRUE(wait_until([&] { return s.status().phase() == "uploading"; }));
    s.stop_spoke();
    while (w->Write(m)) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    const grpc::Status st = w->Finish();
    EXPECT_FALSE(r.ok());
    EXPECT_TRUE(!st.ok() || !r.error().empty());
}

/// @brief Malformed uploads and unknown actions are refused with a reason.
TEST_F(Update, BadCallsAreRefused)
{
    EXPECT_FALSE(s.action("format-disk").ok());
    EXPECT_FALSE(s.action("install", "../../etc").ok());
    EXPECT_NE(s.action("reboot").message().find("1011"), std::string::npos);
    {
        std::lock_guard<std::mutex> lk(device.mu);
        device.reboot_broken = true;
    }
    const std::string failed = s.action("reboot").message();
    EXPECT_NE(failed.find("[1019] The device could not be restarted"), std::string::npos) << failed;
    EXPECT_EQ(failed.find("unreachable"), std::string::npos) << failed;
    EXPECT_NE(s.upload(fake_package("2.0.0", 5000, "UNSIGNED")).error().find("signature"), std::string::npos);
    EXPECT_NE(s.upload(fake_package("2.0.0", 900000), 0, 300 * 1024).error().find("256 KiB"), std::string::npos);
    grpc::ClientContext c;
    istate::UploadUpdateReply r;
    auto w = s.api->UploadUpdate(&c, &r);
    w->Write(istate::UploadUpdateChunk()); // no size
    w->WritesDone();
    EXPECT_EQ(w->Finish().error_code(), grpc::StatusCode::INVALID_ARGUMENT);
}

/// @brief Nobody can read a package without its transfer id.
TEST_F(Update, FetchPackageNeedsAnOffer)
{
    auto hub = ota::OtaHub::NewStub(grpc::CreateChannel("unix:" + s.dir.path + "/run/ota.sock", grpc::InsecureChannelCredentials()));
    grpc::ClientContext c;
    ota::PackageRequest q;
    q.set_transfer_id("guess");
    auto rd = hub->FetchPackage(&c, q);
    ota::PackageData d;
    EXPECT_FALSE(rd->Read(&d));
    EXPECT_EQ(rd->Finish().error_code(), grpc::StatusCode::NOT_FOUND);
}

/// @brief HQ's update from the file to the confirmed slot, across the reboot.
TEST_F(Update, OrderedByHqUntilConfirmed)
{
    const std::string swu = fake_package("2.0.0", 700000);
    ASSERT_TRUE(s.order(swu, "2.0.0").ok());
    EXPECT_EQ(s.order(swu, "2.0.0", "c2").code, Errc::Busy);
    ASSERT_TRUE(wait_until([&] { return device.reboots == 1; })) << s.phases() << s.last_detail();
    EXPECT_FALSE(s.fs.exists(s.download()));
    device.boot("B", agent_pb::SLOT_HEALTH_TRIAL, "2.0.0");
    s.power_cycle();
    ASSERT_TRUE(wait_until([&] { return s.phases() == "1234"; })) << s.phases();
    EXPECT_EQ(s.order(fake_package("3.0.0", 5000), "3.0.0", "c3").code, Errc::Busy); // unconfirmed trial
    {
        std::lock_guard<std::mutex> lk(device.mu);
        device.health = agent_pb::SLOT_HEALTH_CONFIRMED; // the agent's health gate
    }
    ASSERT_TRUE(wait_until([&] { return s.phases() == "12345"; })) << s.phases();
    EXPECT_EQ(s.reports.back().command_id, "c1");
    EXPECT_EQ(s.reports.back().running_version, "2.0.0");
    EXPECT_FALSE(s.core->ops().updating());
    // Ordered again: already done, nothing is installed twice.
    ASSERT_TRUE(s.order(swu, "2.0.0", "c4").ok());
    EXPECT_EQ(s.reports.back().command_id, "c4");
    EXPECT_EQ(s.reports.back().phase, istate::UpdatePhase::Confirmed);
    EXPECT_EQ(device.reboots, 1);
}

/// @brief The new slot does not hold: the old one comes back and HQ is told.
TEST_F(Update, RolledBackIsReported)
{
    ASSERT_TRUE(s.order(fake_package("2.0.0", 5000), "2.0.0").ok());
    ASSERT_TRUE(wait_until([&] { return device.reboots == 1; }));
    device.boot("B", agent_pb::SLOT_HEALTH_TRIAL, "2.0.0");
    s.power_cycle();
    ASSERT_TRUE(wait_until([&] { return s.phases() == "1234"; }));
    device.boot("A", agent_pb::SLOT_HEALTH_CONFIRMED, "1.0.0");
    s.power_cycle();
    ASSERT_TRUE(wait_until([&] { return s.phases() == "12347"; })) << s.phases();
    EXPECT_EQ(s.reports.back().running_version, "1.0.0");
}

/// @brief Never came up in the new slot at all.
TEST_F(Update, RolledBackBeforeTheTrialWasSeen)
{
    ASSERT_TRUE(s.order(fake_package("2.0.0", 5000), "2.0.0").ok());
    ASSERT_TRUE(wait_until([&] { return device.reboots == 1; }));
    device.boot("A", agent_pb::SLOT_HEALTH_CONFIRMED, "1.0.0");
    s.power_cycle();
    ASSERT_TRUE(wait_until([&] { return s.phases() == "1237"; })) << s.phases();
}

/// @brief Bad orders are refused; bad packages fail, leave nothing behind and free the way.
TEST_F(Update, BadOrdersFail)
{
    istate::UpdateRequest q;
    q.path = "/nonexistent";
    q.size_bytes = 5;
    EXPECT_EQ(s.core->ops().apply_update(q).code, Errc::InvalidArgument); // no sha256
    EXPECT_EQ(s.phases(), "");
    ASSERT_TRUE(s.order(fake_package("2.0.0", 5000, "UNSIGNED"), "2.0.0").ok());
    ASSERT_TRUE(wait_until([&] { return s.phases() == "16"; })) << s.phases();
    EXPECT_NE(s.last_detail().find("signature"), std::string::npos);
    ASSERT_TRUE(wait_until([&] { return !s.core->ops().updating(); }));
    ASSERT_TRUE(s.order(fake_package("2.0.0", 5000), "2.0.1").ok());
    ASSERT_TRUE(wait_until([&] { return s.phases() == "1616"; })) << s.phases();
    EXPECT_NE(s.last_detail().find("holds version 2.0.0"), std::string::npos);
    EXPECT_TRUE(device.uploads.empty());
    EXPECT_FALSE(s.fs.exists(s.download()));
    device.fail_install = "write error";
    ASSERT_TRUE(wait_until([&] { return !s.core->ops().updating(); }));
    ASSERT_TRUE(s.order(fake_package("2.0.0", 5000), "2.0.0").ok());
    ASSERT_TRUE(wait_until([&] { return s.phases() == "1616126"; })) << s.phases();
    EXPECT_EQ(s.last_detail(), "write error");
}

/// @brief istate restarts while the file goes to the agent: it carries on by itself.
TEST_F(Update, RestartDuringTransferContinues)
{
    device.break_after = 100000;
    device.stopping = false;
    ASSERT_TRUE(s.order(fake_package("2.0.0", 60000000), "2.0.0").ok());
    ASSERT_TRUE(wait_until([&] {
        std::lock_guard<std::mutex> lk(device.mu);
        return !device.offsets.empty();
    }));
    s.halt(); // same boot
    EXPECT_EQ(s.phases(), "1");
    s.start();
    ASSERT_TRUE(wait_until([&] { return device.reboots == 1; }, 30000)) << s.phases() << s.last_detail();
    EXPECT_EQ(s.phases(), "123");
}

/// @brief The end result reaches HQ even when nobody could store it at first.
TEST_F(Update, EndResultIsRepeatedUntilStored)
{
    s.store_reports = false;
    ASSERT_TRUE(s.order(fake_package("2.0.0", 5000, "OTHERHW"), "2.0.0").ok());
    ASSERT_TRUE(wait_until([&] { return s.phases() == "16"; }));
    s.halt();
    s.reports.clear();
    s.store_reports = true;
    s.start();
    EXPECT_EQ(s.phases(), "6");
    s.halt();
    s.reports.clear();
    s.start();
    EXPECT_EQ(s.phases(), "");
}

/// @brief Outside the maintenance window the staged package waits, also across a restart.
TEST_F(Update, WaitsForTheMaintenanceWindow)
{
    s.halt();
    s.fs.remove(s.pst() + "/system", true);
    s.fs.remove(s.pst() + "/state", true);
    s.ota_yaml = "enabled: true\nmaintenance_windows:\n  - {day: '*', start: '02:00', end: '04:00'}\n"; // it is 22:13
    s.start();
    ASSERT_TRUE(s.order(fake_package("2.0.0", 5000), "2.0.0").ok());
    ASSERT_TRUE(wait_until([&] { return s.last_detail().find("maintenance window") != std::string::npos; })) << s.last_detail();
    s.halt();
    s.start();
    ASSERT_TRUE(wait_until([&] { return s.last_detail().find("maintenance window") != std::string::npos; }));
    EXPECT_EQ(s.phases(), "1");
    s.ts.wall += 4ll * 3600 * 1'000'000'000;
    ASSERT_TRUE(wait_until([&] { return device.reboots == 1; })) << s.phases() << s.last_detail();
}

/// @brief Longest wait for an install by the real agent: 5 to 13 s were seen on a busy machine.
constexpr int kRealInstallMs = 60000;

/// @brief The same against the real zion-ota-agent.
TEST(RealAgentUpdate, UploadResumeInstall)
{
    if (!RealAgent::binary()) GTEST_SKIP() << "ZION_OTA_AGENT does not name a zion-ota-agent binary";
    RealAgent device;
    UpdateStack s(device.target());
    auto st = s.status();
    ASSERT_TRUE(st.available()) << st.error();
    ASSERT_EQ(st.slots_size(), 2);
    EXPECT_EQ(st.slots(0).os_version(), "1.0.0");
    EXPECT_EQ(st.slots(0).health(), "confirmed");
    EXPECT_FALSE(s.upload(device.package("2.0.0", 5000, false)).ok());

    const std::string swu = device.package("2.0.0", 3000000);
    EXPECT_FALSE(s.upload(swu, 1500000).ok());
    wait_until([&] { return s.status().phase() == "idle"; });
    auto r = s.upload(swu);
    ASSERT_TRUE(r.ok()) << r.error();
    EXPECT_EQ(r.version(), "2.0.0");
    auto a = s.action("install", r.package_id());
    ASSERT_TRUE(a.ok()) << a.message();
    ASSERT_TRUE(wait_until([&] { return s.status().phase() == "awaiting-reboot"; }, kRealInstallMs)) << s.status().ShortDebugString();
    st = s.status();
    EXPECT_EQ(st.slots(1).health(), "pending-boot");
    EXPECT_TRUE(st.slots(1).next_boot());
}

/// @brief HQ's update against the real agent, with the reboot played by the fake device.
TEST(RealAgentUpdate, OrderedByHq)
{
    if (!RealAgent::binary()) GTEST_SKIP() << "ZION_OTA_AGENT does not name a zion-ota-agent binary";
    RealAgent device;
    UpdateStack s(device.target());
    ASSERT_TRUE(s.order(device.package("2.0.0", 3000000), "2.0.0").ok());
    ASSERT_TRUE(wait_until([&] { return s.phases() == "123"; }, kRealInstallMs)) << s.phases() << s.last_detail();
    device.reboot_into("b", "trial", "2.0.0");
    s.power_cycle();
    ASSERT_TRUE(wait_until([&] { return s.phases() == "1234"; })) << s.phases() << s.last_detail();
    EXPECT_EQ(s.order(device.package("3.0.0", 5000), "3.0.0", "c2").code, Errc::Busy);
    device.health("PASS"); // the agent confirms by itself
    ASSERT_TRUE(wait_until([&] { return s.phases() == "12345"; })) << s.phases() << s.last_detail();
    EXPECT_EQ(s.reports.back().running_version, "2.0.0");
}

/// @brief The new system fails its health check: the real agent goes back, and that is what HQ hears.
TEST(RealAgentUpdate, UnhealthySystemIsRolledBack)
{
    if (!RealAgent::binary()) GTEST_SKIP() << "ZION_OTA_AGENT does not name a zion-ota-agent binary";
    RealAgent device;
    UpdateStack s(device.target());
    ASSERT_TRUE(s.order(device.package("2.0.0", 300000), "2.0.0").ok());
    ASSERT_TRUE(wait_until([&] { return s.phases() == "123"; }, kRealInstallMs)) << s.phases() << s.last_detail();
    device.reboot_into("b", "trial", "2.0.0");
    s.power_cycle();
    ASSERT_TRUE(wait_until([&] { return s.phases() == "1234"; })) << s.phases() << s.last_detail();
    EXPECT_FALSE(wait_until([&] { return ::access(device.at("root/boot/slot_b").c_str(), F_OK) != 0; }, 2000)); // no verdict, no decision
    device.health("FAIL");
    ASSERT_TRUE(wait_until([&] { return ::access(device.at("root/boot/slot_b").c_str(), F_OK) != 0; })); // slot A is next
    device.reboot_into("a", "confirmed", "1.0.0");
    s.power_cycle();
    ASSERT_TRUE(wait_until([&] { return s.phases() == "12347"; })) << s.phases() << s.last_detail();
    EXPECT_EQ(s.reports.back().running_version, "1.0.0");
}
