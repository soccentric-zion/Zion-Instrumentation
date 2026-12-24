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
 * @file daemons/istate/test/test_hq_config.cpp
 * @brief HQ configuration: what is refused, what is applied and what HQ is told.
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include <gtest/gtest.h>

#include "instr/istate/core.h"
#include "instr/istate/hq_config.h"
#include "instr/platform/simulated.h"
#include "support/signer.h"

using namespace instr;
using namespace instr::istate;
using instr_test::Signer;
namespace agent = zionhq::agent;
using R = agent::ConfigReport;

namespace
{

const char* const kDhcp = "hostname: a\nconfirm_window_s: 30\ninterfaces:\n  - {name: end0, type: ethernet}\n";
const char* const kStatic = "interfaces:\n  - {name: end0, type: ethernet, ipv4: {method: static, addresses: [10.0.0.5/24]}}\n";

struct ConfigPushTest : ::testing::Test
{
    SimulatedFileSystem fs;
    platform::SimulatedPlatform plat;
    ManualTimeSource ts;
    MemorySink sink;
    Logger log{sink, ts};
    Signer signer;
    HqConfig::Trust trust{"device-1", signer.public_key, 0};
    bool hq_online = true;
    uint64_t network_revision = 0;   ///< Of the last delivery to networkd.
    std::unique_ptr<IstateCore> core;
    std::unique_ptr<HqConfig> config;

    void SetUp() override
    {
        restart();
    }
    void restart()
    {
        config.reset();
        core.reset();
        IstateOptions o;
        o.pst_root = "/pst";
        o.run_dir = "/run/instrumentation";
        core = std::make_unique<IstateCore>(o, fs, plat, ts, log);
        core->set_hq_online_fn([this] { return hq_online; });
        core->set_relay_fn([this](const std::string& daemon, const transport::GenericHubMsg& m) {
            if (daemon == "networkd" && m.has_config) network_revision = m.config.revision();
            return true;
        });
        for (const char* other : {"alarms", "telemetry", "networkd"}) core->config_service().set_schema(other, *load_schema_text(R"({"type":"object"})"));
        core->config_service().set_schema("monitord", *load_schema_text(R"({"type":"object","additionalProperties":false,"properties":{"interval":{"type":"number","minimum":1},"level":{"type":"string"}}})"));
        config = std::make_unique<HqConfig>(
            *core, [this] { return trust; },
            [this](uint64_t r) {
                trust.revision = r;
                return Error::none();
            });
        core->boot({{"monitord", "interval: 5\nlevel: INFO\n"}, {"telemetry", "interval: 30\n"}, {"networkd", kDhcp}});
    }
    agent::ConfigPush push(uint64_t revision, const std::map<std::string, std::string>& docs, const std::string& device = "device-1") const
    {
        agent::ConfigPayload p;
        p.set_device_id(device);
        p.set_revision(revision);
        for (const auto& kv : docs) (*p.mutable_daemon_yaml())[kv.first] = kv.second;
        agent::ConfigPush out;
        out.set_payload(p.SerializeAsString());
        out.set_signature(signer.sign(out.payload()));
        return out;
    }
    std::vector<agent::ConfigReport> reports()
    {
        std::vector<agent::ConfigReport> out;
        for (const auto& o : core->outbox().read(0, 1000, 1'000'000))
            if (o.frame.has_config_report()) out.push_back(o.frame.config_report());
        return out;
    }
    std::string value(const std::string& daemon, const std::string& key)
    {
        return core->config_service().get(daemon)->raw(key);
    }
    void pass(double s)
    {
        ts.mono += uint64_t(s * 1e9);
        core->tick_changes();
        config->tick();
    }
    void networkd_applies()
    {
        transport::GenericSpokeMsg m;
        m.daemon = "networkd";
        m.type = "config_ack";
        m.payload_json = "{\"revision\":" + std::to_string(network_revision) + ",\"applied\":true}";
        core->on_spoke_msg(m);
    }
    bool is_static()
    {
        return core->config_service().get("networkd")->to_yaml().find("10.0.0.5/24") != std::string::npos;
    }
};

} // namespace

TEST_F(ConfigPushTest, AppliesAndReportsAGoodPush)
{
    config->receive(push(3, {{"monitord", "interval: 9\n"}, {"telemetry", "interval: 60\n"}}));
    ASSERT_EQ(reports().size(), 1u);
    EXPECT_EQ(reports()[0].result(), R::APPLIED) << reports()[0].error();
    EXPECT_EQ(reports()[0].revision(), 3u);
    EXPECT_EQ(trust.revision, 3u);
    EXPECT_EQ(value("monitord", "interval"), "9");
    EXPECT_EQ(value("monitord", "level"), "INFO");
    EXPECT_EQ(value("telemetry", "interval"), "60");
    EXPECT_EQ(core->config_service().get("monitord")->origin_of("interval"), Origin::Hq);

    // The report got lost: the same push is answered again and not applied again.
    ASSERT_TRUE(core->config_service().set("monitord", "interval: 7\n", Origin::Local, false).ok);
    restart();
    config->receive(push(3, {{"monitord", "interval: 9\n"}}));
    ASSERT_EQ(reports().size(), 2u);
    EXPECT_EQ(reports()[1].result(), R::APPLIED);
    EXPECT_EQ(value("monitord", "interval"), "7");
}

TEST_F(ConfigPushTest, RefusesWhatHqDidNotSign)
{
    auto p = push(1, {{"monitord", "interval: 9\n"}});
    p.mutable_payload()->back() ^= 1;
    config->receive(p);
    p = push(1, {{"monitord", "interval: 9\n"}});
    p.clear_signature();
    config->receive(p);
    p.set_signature(Signer().sign(p.payload()));
    config->receive(p);
    trust.signing_key.clear();
    config->receive(push(1, {{"monitord", "interval: 9\n"}}));
    ASSERT_EQ(reports().size(), 4u);
    for (const auto& r : reports()) EXPECT_EQ(r.result(), R::REJECTED_SIGNATURE);
    EXPECT_EQ(value("monitord", "interval"), "5");
    EXPECT_EQ(trust.revision, 0u);
}

TEST_F(ConfigPushTest, RefusesOtherDevicesOldRevisionsAndUnknownDaemons)
{
    trust.revision = 5;
    config->receive(push(6, {{"monitord", "interval: 9\n"}}, "device-2"));
    config->receive(push(4, {{"monitord", "interval: 9\n"}}));
    config->receive(push(6, {{"../monitord", "interval: 9\n"}}));
    ASSERT_EQ(reports().size(), 3u);
    for (const auto& r : reports()) EXPECT_EQ(r.result(), R::REJECTED_INVALID);
    EXPECT_EQ(value("monitord", "interval"), "5");
    EXPECT_EQ(trust.revision, 5u);
}

TEST_F(ConfigPushTest, OneBadDocumentRefusesAll)
{
    config->receive(push(1, {{"monitord", "interval: 0\n"}, {"telemetry", "interval: 60\n"}, {"alarms", "enabled: true\n"}}));
    ASSERT_EQ(reports().size(), 1u);
    EXPECT_EQ(reports()[0].result(), R::REJECTED_INVALID);
    EXPECT_NE(reports()[0].error().find("interval"), std::string::npos) << reports()[0].error();
    EXPECT_EQ(value("telemetry", "interval"), "30");
    EXPECT_EQ(value("monitord", "interval"), "5");
}

TEST_F(ConfigPushTest, KeepsWhatTheOperatorSet)
{
    ASSERT_TRUE(core->config_service().set("monitord", "level: DEBUG\n", Origin::Local, false).ok);
    config->receive(push(1, {{"monitord", "interval: 9\nlevel: ERROR\n"}}));
    ASSERT_EQ(reports().size(), 1u);
    EXPECT_EQ(reports()[0].result(), R::PARTIAL);
    ASSERT_EQ(reports()[0].kept_local_paths_size(), 1);
    EXPECT_EQ(reports()[0].kept_local_paths(0), "monitord.level");
    EXPECT_EQ(value("monitord", "level"), "DEBUG");
    EXPECT_EQ(value("monitord", "interval"), "9");
}

/// @brief A full disk changes nothing and is no verdict; HQ's next try succeeds.
TEST_F(ConfigPushTest, StorageFailureChangesNothing)
{
    fs.fail_writes_after(1);
    config->receive(push(1, {{"monitord", "interval: 9\n"}, {"telemetry", "interval: 60\n"}}));
    fs.fail_writes_after(0);
    EXPECT_TRUE(reports().empty());
    EXPECT_EQ(value("monitord", "interval"), "5");
    EXPECT_EQ(trust.revision, 0u);
    config->receive(push(1, {{"monitord", "interval: 9\n"}, {"telemetry", "interval: 60\n"}}));
    ASSERT_EQ(reports().size(), 1u);
    EXPECT_EQ(value("telemetry", "interval"), "60");
}

TEST_F(ConfigPushTest, NetworkSettingsAreReportedAfterTheirTrial)
{
    config->receive(push(1, {{"networkd", kStatic}, {"monitord", "interval: 9\n"}}));
    EXPECT_TRUE(reports().empty());
    pass(1);
    networkd_applies();
    config->receive(push(1, {{"networkd", kStatic}, {"monitord", "interval: 9\n"}})); // sent again meanwhile
    EXPECT_TRUE(reports().empty());
    pass(31);
    ASSERT_EQ(reports().size(), 1u);
    EXPECT_EQ(reports()[0].result(), R::APPLIED);
    EXPECT_TRUE(is_static());
    EXPECT_EQ(trust.revision, 1u);
}

TEST_F(ConfigPushTest, NetworkSettingsThatCutOffHqAreRolledBackAndReported)
{
    config->receive(push(1, {{"networkd", kStatic}, {"monitord", "interval: 9\n"}}));
    pass(1);
    networkd_applies();
    hq_online = false;
    pass(31);
    ASSERT_EQ(reports().size(), 1u);
    EXPECT_EQ(reports()[0].result(), R::ROLLED_BACK);
    EXPECT_FALSE(reports()[0].error().empty());
    EXPECT_FALSE(is_static());
    EXPECT_EQ(value("monitord", "interval"), "9"); // only the network settings go back
    pass(100);
    EXPECT_EQ(reports().size(), 1u);
}

/// @brief Power is lost during the trial: the settings go back, and HQ hears of it after the restart.
TEST_F(ConfigPushTest, RestartDuringTheTrial)
{
    config->receive(push(1, {{"networkd", kStatic}}));
    pass(1);
    restart();
    EXPECT_FALSE(is_static());
    pass(1);
    ASSERT_EQ(reports().size(), 1u);
    EXPECT_EQ(reports()[0].result(), R::ROLLED_BACK);
}
