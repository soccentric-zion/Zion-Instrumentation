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
 * @file daemons/ota/test/test_domain.cpp
 * @brief ota domain tests (REQ §7.9, §12): policy, transfers with resume, installs, all against an agent on a real socket
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include <gtest/gtest.h>

#include "../../../test/support/fake_ota_agent.h"
#include "instr/common/config.h"
#include "instr/common/filesystem.h"
#include "instr/common/json.h"
#include "instr/ota/daemon.h"

using namespace instr;
using namespace instr::ota;
using namespace instr_test;

namespace
{
/// @brief A package held in memory; may be told to break.
struct MemoryPackage
{
    std::string data;                   ///< The package.
    std::vector<uint64_t> opened;       ///< Offsets it was opened at.
    uint64_t break_at = 0;              ///< The source fails here; 0 = never.
    bool rewinds = true;                ///< False: opens once only.

    struct Reader : PackageReader
    {
        MemoryPackage& p;
        uint64_t at;
        Reader(MemoryPackage& pkg, uint64_t offset) : p(pkg), at(offset)
        {
        }
        Result<std::string> next() override
        {
            if (p.break_at && at >= p.break_at) return Result<std::string>::fail(Errc::Io, "download broke");
            std::string c = p.data.substr(at, 10000);
            at += c.size();
            return Result<std::string>::good(c);
        }
    };
    OtaCore::FetchFn fetch()
    {
        return [this](uint64_t offset) {
            if (!rewinds && !opened.empty()) return Result<std::unique_ptr<PackageReader>>::fail(Errc::Io, "cannot repeat");
            opened.push_back(offset);
            return Result<std::unique_ptr<PackageReader>>::good(std::make_unique<Reader>(*this, offset));
        };
    }
    UploadJob job() const
    {
        UploadJob j;
        j.filename = "os.swu";
        j.size_bytes = data.size();
        j.sha256 = crypto::sha256(data).hex();
        return j;
    }
};

/// @brief The schema that ships.
JValue schema()
{
    NativeFileSystem fs;
    return *load_schema_text(*fs.read(std::string(REPO_ROOT) + "/schemas/ota.schema.json"));
}

struct Fixture : ::testing::Test
{
    TempDir dir;
    FakeOtaAgent device{dir.path + "/agent.sock"};
    SimulatedFileSystem fs;
    ManualTimeSource ts;
    StderrSink sink;
    Logger log{sink, ts};
    std::unique_ptr<AgentClient> client;
    std::unique_ptr<OtaCore> core;
    std::mutex mu;
    std::vector<OtaProgressEvent> events;

    void SetUp() override
    {
        restart();
    }
    void restart()
    {
        core.reset();
        client = std::make_unique<AgentClient>(device.target());
        core = std::make_unique<OtaCore>(fs, *client, ts, log, "/pst/state/ota");
        core->set_event_sink([this](const OtaProgressEvent& e) {
            std::lock_guard<std::mutex> lk(mu);
            events.push_back(e);
        });
    }
    std::vector<std::string> stages()
    {
        std::lock_guard<std::mutex> lk(mu);
        std::vector<std::string> out;
        for (const auto& e : events) out.push_back(e.stage);
        return out;
    }
    bool saw(const std::string& stage)
    {
        const auto s = stages();
        return std::find(s.begin(), s.end(), stage) != s.end();
    }
    void configure(const std::string& yaml)
    {
        auto d = ConfigDocument::parse(yaml, schema(), "test");
        ASSERT_TRUE(d.ok());
        Error e = core->apply_config(*d);
        ASSERT_TRUE(e.ok()) << e.str();
    }
};
using Ota = Fixture;
} // namespace

/// @brief Dotted-numeric version comparison orders releases correctly.
TEST(OtaVersions, CompareDotted)
{
    EXPECT_GT(compare_versions("1.2.10", "1.2.9"), 0);
    EXPECT_LT(compare_versions("1.2.9", "1.2.10"), 0);
    EXPECT_EQ(compare_versions("v2.0.0", "2.0.0"), 0);
    EXPECT_EQ(compare_versions("1.0.0", "1.0"), 0); // padded
    EXPECT_GT(compare_versions("2.0.0-rc1", "1.9"), 0);
}

/// @brief Maintenance windows, including one past midnight.
TEST(OtaMaintenance, Windows)
{
    const int64_t wed_0153 = 1'700'013'180, wed_0250 = 1'700'016'600; // 2023-11-15 UTC
    EXPECT_TRUE(in_maintenance_window({}, wed_0153));
    EXPECT_FALSE(in_maintenance_window({{"*", "02:00", "04:00"}}, wed_0153));
    EXPECT_TRUE(in_maintenance_window({{"*", "02:00", "04:00"}}, wed_0250));
    EXPECT_FALSE(in_maintenance_window({{"mon,sun", "02:00", "04:00"}}, wed_0250));
    EXPECT_TRUE(in_maintenance_window({{"tue", "22:00", "04:00"}}, wed_0250));  // opened Tuesday evening
    EXPECT_FALSE(in_maintenance_window({{"wed", "22:00", "04:00"}}, wed_0250)); // opens tonight
    EXPECT_FALSE(parse_time_of_day("25:00").ok());
    EXPECT_FALSE(parse_time_of_day("2:00").ok());
}

/// @brief A window that cannot be read refuses the configuration (§9).
TEST_F(Ota, BadWindowIsRefused)
{
    auto d = ConfigDocument::parse("enabled: true\nmaintenance_windows:\n  - {day: '*', start: '2am', end: '04:00'}\n", schema(), "test");
    ASSERT_TRUE(d.ok());
    EXPECT_FALSE(core->apply_config(*d).ok());
}

/// @brief Without the agent there are no slots, and the reason is given.
TEST_F(Ota, StatusSaysWhyWhenTheAgentIsGone)
{
    device.stop();
    const JValue s = core->status();
    EXPECT_FALSE(s.get_bool("available", true));
    EXPECT_NE(s.get_string("error").find("unreachable"), std::string::npos) << s.dump();
    EXPECT_TRUE(s.find("slots")->items().empty());
}

/// @brief Only slots that exist are shown, with nothing invented for them.
TEST_F(Ota, StatusShowsRealSlots)
{
    JValue s = core->status();
    ASSERT_EQ(s.find("slots")->items().size(), 2u);
    const JValue& a = s.find("slots")->items()[0];
    EXPECT_EQ(a.get_string("name"), "A");
    EXPECT_EQ(a.get_string("os_version"), "1.0.0");
    EXPECT_EQ(a.get_string("health"), "confirmed");
    EXPECT_TRUE(a.get_bool("running"));
    const JValue& b = s.find("slots")->items()[1];
    EXPECT_EQ(b.get_string("os_version"), "");
    EXPECT_EQ(b.get_string("health"), "unknown");
    device.has_slot_b = false;
    s = core->status();
    EXPECT_EQ(s.find("slots")->items().size(), 1u);
}

/// @brief A good package is staged, inspected and remembered across a restart.
TEST_F(Ota, UploadStagesAndRemembers)
{
    MemoryPackage p{fake_package("2.0.0", 300000)};
    auto r = core->upload(p.job(), p.fetch());
    ASSERT_TRUE(r.ok()) << r.error.str();
    EXPECT_TRUE((*r).get_bool("ok"));
    EXPECT_EQ((*r).get_string("version"), "2.0.0");
    const std::string id = (*r).get_string("package_id");
    EXPECT_EQ(device.uploads[id].data, p.data);
    restart();
    EXPECT_EQ(core->status().get_string("package_id"), id);
    device.uploads.clear(); // deleted behind our back
    EXPECT_EQ(core->status().get_string("package_id"), "");
}

/// @brief The agent dies in the middle; the upload continues where it stopped.
TEST_F(Ota, UploadResumesAfterAgentFailure)
{
    MemoryPackage p{fake_package("2.0.0", 300000)};
    device.break_after = 100000;
    auto r = core->upload(p.job(), p.fetch());
    ASSERT_TRUE(r.ok()) << r.error.str();
    ASSERT_EQ(device.offsets.size(), 2u);
    EXPECT_GE(device.offsets[1], 100000u);
    EXPECT_EQ(p.opened[1], device.offsets[1]);
    EXPECT_EQ(device.uploads.begin()->second.data, p.data);
}

/// @brief The source breaks: the part is kept, and the next upload only sends the rest.
TEST_F(Ota, BrokenSourceIsResumedByTheNextUpload)
{
    MemoryPackage p{fake_package("2.0.0", 300000)};
    p.break_at = 200000;
    auto r = core->upload(p.job(), p.fetch());
    ASSERT_FALSE(r.ok());
    EXPECT_NE(r.error.message.find("download broke"), std::string::npos);
    p.break_at = 0;
    restart(); // also across a restart of this daemon
    uint64_t held = 0;
    ASSERT_TRUE(wait_until([&] {
        std::lock_guard<std::mutex> lk(device.mu);
        held = device.uploads.begin()->second.data.size();
        return held > 0;
    }));
    r = core->upload(p.job(), p.fetch());
    ASSERT_TRUE(r.ok()) << r.error.str();
    EXPECT_GT(p.opened.back(), 0u);
    EXPECT_EQ(device.uploads.begin()->second.data, p.data);
}

/// @brief A package the device already holds is not sent again.
TEST_F(Ota, CompletePackageIsNotSentAgain)
{
    MemoryPackage p{fake_package("2.0.0", 50000)};
    ASSERT_TRUE(core->upload(p.job(), p.fetch()).ok());
    auto r = core->upload(p.job(), p.fetch());
    ASSERT_TRUE(r.ok());
    EXPECT_TRUE((*r).get_bool("ok"));
    EXPECT_EQ(p.opened.size(), 1u);
}

/// @brief When the source cannot repeat, the first failure is what gets reported.
TEST_F(Ota, SourceThatCannotRepeatReportsTheRealFailure)
{
    MemoryPackage p{fake_package("2.0.0", 300000)};
    p.rewinds = false;
    device.break_after = 100000;
    auto r = core->upload(p.job(), p.fetch());
    ASSERT_FALSE(r.ok());
    EXPECT_NE(r.error.message.find("agent restarting"), std::string::npos) << r.error.str();
}

/// @brief Unsigned, foreign, too old and damaged packages are refused and removed.
TEST_F(Ota, BadPackagesAreRefusedAndRemoved)
{
    configure("enabled: true\nmin_version: 1.5.0\n");
    for (const auto& c : std::vector<std::pair<std::string, std::string>>{{fake_package("2.0.0", 5000, "UNSIGNED"), "signature"}, {fake_package("2.0.0", 5000, "OTHERHW"), "not for this device"}, {fake_package("1.4.9", 5000), "minimum version"}})
    {
        MemoryPackage p{c.first};
        auto r = core->upload(p.job(), p.fetch());
        ASSERT_TRUE(r.ok()) << r.error.str();
        EXPECT_FALSE((*r).get_bool("ok"));
        EXPECT_NE((*r).get_string("error").find(c.second), std::string::npos) << (*r).dump();
        EXPECT_EQ((*r).get_string("package_id"), "");
        EXPECT_TRUE(device.uploads.empty());
    }
    MemoryPackage p{fake_package("2.0.0", 5000)};
    UploadJob j = p.job();
    j.sha256 = std::string(64, '0');
    auto r = core->upload(j, p.fetch());
    EXPECT_EQ(r.error.code, Errc::Corrupt);
}

/// @brief An install reports its progress and ends waiting for a reboot.
TEST_F(Ota, InstallReportsProgress)
{
    MemoryPackage p{fake_package("2.0.0", 5000)};
    const std::string id = (*core->upload(p.job(), p.fetch())).get_string("package_id");
    ASSERT_TRUE(core->install(id, false).ok());
    ASSERT_TRUE(wait_until([&] { return saw("awaiting-reboot"); }));
    EXPECT_TRUE(saw("writing-rootfs"));
    const JValue s = core->status();
    EXPECT_EQ(s.get_string("phase"), "awaiting-reboot");
    EXPECT_EQ(s.get_number("percent"), 100);
    EXPECT_EQ(s.find("slots")->items()[1].get_string("health"), "pending-boot");
    EXPECT_TRUE(core->agent().reboot().ok());
}

/// @brief A failed install says why; cancelling works while it runs.
TEST_F(Ota, InstallFailureAndCancel)
{
    MemoryPackage p{fake_package("2.0.0", 5000)};
    const std::string id = (*core->upload(p.job(), p.fetch())).get_string("package_id");
    device.fail_install = "write error on /boot/Image";
    ASSERT_TRUE(core->install(id, false).ok());
    ASSERT_TRUE(wait_until([&] { return core->status().get_string("detail") == "write error on /boot/Image"; })) << core->status().dump();
    EXPECT_EQ(core->agent().reboot().code, Errc::Busy);
    EXPECT_FALSE(core->cancel().ok());
    device.hold_install = true;
    ASSERT_TRUE(core->install(id, false).ok());
    ASSERT_TRUE(wait_until([&] { return core->status().get_number("percent") == 50; }));
    EXPECT_TRUE(core->cancel().ok());
    EXPECT_TRUE(wait_until([&] { return saw("cancelled"); }));
}

/// @brief Unattended installs wait for the window; an operator does not have to.
TEST_F(Ota, WindowHoldsUnattendedInstallsOnly)
{
    configure("enabled: true\nmaintenance_windows:\n  - {day: '*', start: '02:00', end: '04:00'}\n"); // the clock says 22:13
    MemoryPackage p{fake_package("2.0.0", 5000)};
    const std::string id = (*core->upload(p.job(), p.fetch())).get_string("package_id");
    auto r = core->install(id, true);
    EXPECT_EQ(r.error.code, Errc::Busy);
    EXPECT_NE(r.error.message.find("maintenance"), std::string::npos);
    EXPECT_TRUE(core->install(id, false).ok());
}

/// @brief Trial, confirmation and rollback are each reported once, also across restarts.
TEST_F(Ota, SlotChangesAreReportedOnce)
{
    core->poll();
    EXPECT_TRUE(stages().empty());
    device.boot("B", agent_pb::SLOT_HEALTH_TRIAL, "2.0.0");
    restart(); // the reboot
    core->poll();
    core->poll();
    EXPECT_EQ(stages(), std::vector<std::string>{"trial"});
    EXPECT_EQ(core->agent().discard(std::string(32, 'a')).code, Errc::NotFound);
    ASSERT_TRUE(core->agent().confirm().ok());
    core->poll();
    EXPECT_EQ(stages().back(), "confirmed");
    device.boot("A", agent_pb::SLOT_HEALTH_TRIAL, "3.0.0");
    core->poll();
    device.boot("B", agent_pb::SLOT_HEALTH_CONFIRMED, "2.0.0");
    core->poll();
    EXPECT_EQ(stages(), (std::vector<std::string>{"trial", "confirmed", "trial", "rolled_back"}));
}

/// @brief The command table refuses ids that are not package ids.
TEST_F(Ota, PackageIdsAreValidated)
{
    CommandTable t = build_ota_table(core.get());
    for (const char* op : {"install", "inspect", "discard"})
    {
        EXPECT_FALSE(t.dispatch(op, "{\"package_id\":\"../../etc/passwd\"}").ok) << op;
        EXPECT_FALSE(t.dispatch(op, "{}").ok) << op;
    }
}
