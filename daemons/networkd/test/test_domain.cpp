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
 * @file daemons/networkd/test/test_domain.cpp
 * @brief networkd domain (REQ §12)
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include <gtest/gtest.h>

#include "instr/common/timestamps.h"
#include "instr/networkd/daemon.h"
#include "instr/platform/simulated.h"

using namespace instr;
using namespace instr::networkd;
using namespace instr::networkd::domain;

/// @brief SSH windows expire automatically at their TTL.
TEST(NetworkdRemoteAccess, OpenExpiresAutomatically)
{
    RemoteAccessManager mgr;
    auto w = mgr.open("alice", 60, 1'700'000'000);
    ASSERT_TRUE(w.ok());
    EXPECT_TRUE(mgr.any_active(1'700'000'030));
    auto expired = mgr.sweep(1'700'000'061);
    ASSERT_EQ(expired.size(), 1u);
    EXPECT_EQ(expired[0].operator_name, "alice");
    EXPECT_FALSE(mgr.any_active(1'700'000'062));
}

/// @brief Windows require attribution and are clamped to the TTL cap.
TEST(NetworkdRemoteAccess, RequiresAttributionAndBoundsTtl)
{
    RemoteAccessManager mgr;
    EXPECT_FALSE(mgr.open("", 60, 0).ok()); // must be attributed
    EXPECT_FALSE(mgr.open("bob", 0, 0).ok()); // ttl > 0
    EXPECT_FALSE(mgr.open("bob", 25 * 3600ull, 0).ok()); // ttl ≤ 24h
}

/// @brief Failover ranking prefers reachable interfaces by metric.
TEST(NetworkdFailover, RanksReachablePreferredInterfacesFirst)
{
    std::vector<RankedInterface> cfgs = {{"wwan0", 10}, {"eth0", 5}};
    std::vector<Reachability> probes = {{"eth0", false, 0}, {"wwan0", true, 20}};
    auto ranked = ConnectivityRanker::rank(cfgs, probes);
    ASSERT_EQ(ranked.size(), 2u);
    EXPECT_EQ(ranked[0], "wwan0"); // reachable beats preferred but down
}

namespace
{
/// @brief Build a delivery from YAML.
ConfigDocument document(const std::string& yaml)
{
    auto d = ConfigDocument::parse(yaml, JValue::object(), "test");
    EXPECT_TRUE(d.ok()) << d.error.str();
    return *d;
}
const char* const kKey = "ssh: {authorized_keys: [{user: zion, keys: [\"ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIAABAgMEBQYHCAkKCwwNDg8QERITFBUWFxgZGhscHR4f\"]}]}\n";
} // namespace

/// @brief A delivery reaches the applier; one that breaks a rule does not and says where.
TEST(NetworkdCore, AppliesDeliveriesAndRefusesBadOnes)
{
    platform::SimulatedPlatform plat;
    ManualTimeSource ts;
    RecordingApplier applier;
    NetworkdCore core(plat, ts, &applier);
    EXPECT_FALSE(core.apply().ok()); // nothing delivered yet, nothing invented
    ASSERT_TRUE(core.apply_config(document("interfaces:\n  - name: end0\n    type: ethernet\n    metric: 50\n")).ok());
    ASSERT_EQ(applier.applied().size(), 1u);
    EXPECT_EQ(applier.applied()[0].interfaces.at(0).metric, 50u);
    Error e = core.apply_config(document("dns: {servers: [nonsense]}"));
    EXPECT_FALSE(e.ok());
    EXPECT_NE(e.message.find("[/dns/servers/0]"), std::string::npos) << e.message;
    EXPECT_EQ(applier.applied().size(), 1u);
    EXPECT_EQ(core.current().interfaces.size(), 1u);
}

/// @brief SSH accepts connections only while a window is open, and closes by itself.
TEST(NetworkdCore, SshWindowOpensAndExpires)
{
    platform::SimulatedPlatform plat;
    ManualTimeSource ts;
    ts.wall = 1'800'000'000ll * 1'000'000'000ll;
    RecordingApplier applier;
    NetworkdCore core(plat, ts, &applier);
    ASSERT_TRUE(core.apply_config(document("hostname: a")).ok());
    EXPECT_FALSE(core.open_ssh("alice", 60).ok()) << "no key is set, so nobody could log in";
    ASSERT_TRUE(core.apply_config(document(kKey)).ok());
    ASSERT_TRUE(core.open_ssh("alice", 60).ok());
    EXPECT_TRUE(applier.ssh_open().back());
    EXPECT_TRUE(core.sweep_remote_access().empty());
    ts.wall = 1'800'000'061ll * 1'000'000'000ll;
    EXPECT_EQ(core.sweep_remote_access().size(), 2u); // expired, closed
    EXPECT_FALSE(applier.ssh_open().back());
}
