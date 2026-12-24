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
 * @file test/istate/test_orchestrator.cpp
 * @brief orchestrator tests (REQ §7.1): startup order, registration with
 *
 * proto verification, liveness/hang detection, watchdog policy.
 *
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include <gtest/gtest.h>

#include "instr/istate/orchestrator.h"
#include "instr/transport/transport.h"
#include "instr/platform/simulated.h"

using namespace instr;
using namespace instr::istate;
using namespace instr::platform;

/// @brief The declared startup order matches the §7.1 spec exactly.
TEST(OrchestratorOrder, StartupOrderMatchesSpec)
{
    auto& order = startup_order();
    ASSERT_EQ(order.size(), 9u);
    // Observation daemons start early (§7.1).
    EXPECT_EQ(order[0], "faults");
    EXPECT_EQ(order[1], "monitord");
    EXPECT_EQ(order[2], "hardware");
    // HQ-facing daemons last; OTA/Backup after networkd (tunnel).
    auto pos = [&](const std::string& d) { return std::find(order.begin(), order.end(), d) - order.begin(); };
    EXPECT_GT(pos("ota"), pos("networkd"));
    EXPECT_GT(pos("backup"), pos("networkd"));
    EXPECT_EQ(pos("alarms"), 3u);
    EXPECT_EQ(pos("telemetry"), 5u);
}

/// @brief Dependency edges reference declared spokes only and are consistent.
TEST(OrchestratorOrder, DependencyEdgesConsistent)
{
    auto& order = startup_order();
    for (const auto& kv : dependency_edges())
    {
        size_t self = std::find(order.begin(), order.end(), kv.first) - order.begin();
        for (const auto& dep : kv.second)
        {
            size_t di = std::find(order.begin(), order.end(), dep) - order.begin();
            EXPECT_LT(di, self) << dep << " must start before " << kv.first;
        }
    }
}

/// @brief A proto mismatch at registration is refused and alarms.
TEST(Orchestrator, RegistrationRefusesProtoMismatch)
{
    SimulatedPlatform plat;
    ManualTimeSource ts;
    Orchestrator orch(plat, ts);
    orch.declare_spokes(startup_order());
    std::string reason;
    auto ok = orch.register_spoke("monitord", "1.0.0", instr::transport::kProtoSchemaVersion, {"samples"}, &reason);
    EXPECT_EQ(ok, Orchestrator::Reg::Accepted);
    orch.mark_ready("monitord");

    auto bad = orch.register_spoke("faults", "1.0.0", 999, {}, &reason);
    EXPECT_EQ(bad, Orchestrator::Reg::SchemaMismatch);
    EXPECT_NE(reason.find("mismatch"), std::string::npos);
    // An alarm event was emitted for the refusal (§3.1: refuse + alarm).
    // (verified via the event sink in the integration harness)

    auto unknown = orch.register_spoke("ghost", "1.0.0", 1, {}, &reason);
    EXPECT_EQ(unknown, Orchestrator::Reg::NameMismatch);
}

/// @brief A spoke past the hang timeout is marked Hung and a restart is requested.
TEST(Orchestrator, HangDetectionRequestsRestart)
{
    SimulatedPlatform plat;
    ManualTimeSource ts;
    Orchestrator orch(plat, ts);
    orch.declare_spokes({"monitord"});
    orch.register_spoke("monitord", "1.0.0", 1, {});
    orch.mark_ready("monitord");
    bool probe_alive = false; // hung: probe always fails
    orch.set_probe_fn("monitord", [&] { return probe_alive; });

    // First sweep after the hang timeout: detected + restart requested.
    ts.mono += 31ull * 1'000'000'000ull; // > 30s hang timeout
    auto evs = orch.liveness_sweep(double(ts.mono_ns()) / 1e9, 30);
    bool saw_hung = false, saw_restart = false;
    for (const auto& e : evs)
    {
        if (e.event == "hung") saw_hung = true;
        if (e.event == "restarted") saw_restart = true;
    }
    EXPECT_TRUE(saw_hung);
    EXPECT_TRUE(saw_restart);
    EXPECT_EQ((*orch.spoke("monitord"))->state, SpokeState::Hung);
    // The process that is running but not responding does NOT look healthy.
    EXPECT_FALSE((*orch.spoke("monitord"))->live);
    EXPECT_EQ(plat.unit_restarts().size(), 1u); // restart requested via systemd
}

/// @brief A spoke answering again recovers to Ready.
TEST(Orchestrator, RecoversWhenProbeRespondsAgain)
{
    SimulatedPlatform plat;
    ManualTimeSource ts;
    Orchestrator orch(plat, ts);
    orch.declare_spokes({"monitord"});
    orch.register_spoke("monitord", "1.0.0", 1, {});
    orch.mark_ready("monitord");
    bool alive = false;
    orch.set_probe_fn("monitord", [&] { return alive; });
    ts.mono += 40ull * 1'000'000'000ull;
    orch.liveness_sweep(double(ts.mono_ns()) / 1e9, 30);
    EXPECT_EQ((*orch.spoke("monitord"))->state, SpokeState::Hung);
    alive = true;
    auto evs = orch.liveness_sweep(double(ts.mono_ns()) / 1e9, 30);
    EXPECT_EQ((*orch.spoke("monitord"))->state, SpokeState::Ready);
}

/// @brief The keep-alive condition fails as soon as a required daemon is not answering.
TEST(Orchestrator, RequiredLiveNeedsEveryRequiredDaemon)
{
    SimulatedPlatform plat;
    ManualTimeSource ts;
    Orchestrator orch(plat, ts);
    orch.declare_spokes(startup_order());
    orch.set_required({"faults", "monitord", "hardware", "networkd"});
    ASSERT_TRUE(orch.start_all());
    EXPECT_FALSE(orch.required_live()) << "nothing has registered yet";
    for (const auto& n : {"faults", "monitord", "hardware", "networkd"})
    {
        orch.register_spoke(n, "1.0.0", instr::transport::kProtoSchemaVersion, {});
        orch.mark_ready(n);
    }
    EXPECT_TRUE(orch.required_live());

    // monitord crashes: its channel is gone, so it cannot be pinged.
    bool attached = false;
    orch.set_ping_fn([&](const std::string& d, uint64_t) { return d != "monitord" || attached; });
    ts.mono += 1'000'000'000ull;
    auto evs = orch.liveness_sweep(0, 30);
    EXPECT_FALSE(orch.required_live());
    EXPECT_TRUE(orch.degraded());
    ASSERT_EQ(evs.size(), 1u);
    EXPECT_EQ(evs[0].daemon + " " + evs[0].event, "monitord degraded");
    EXPECT_TRUE(plat.unit_restarts().empty()) << "systemd restarts what exits";

    // It comes back.
    attached = true;
    orch.register_spoke("monitord", "1.0.0", instr::transport::kProtoSchemaVersion, {});
    orch.note_spoke_activity("monitord");
    EXPECT_TRUE(orch.required_live());

    // Stopping one on purpose is not a failure.
    EXPECT_TRUE(orch.control("monitord", "stop").ok());
    EXPECT_TRUE(orch.required_live());
}

/// @brief A refused or unknown unit request is reported, not swallowed.
TEST(Orchestrator, ControlReportsFailure)
{
    SimulatedPlatform plat;
    ManualTimeSource ts;
    Orchestrator orch(plat, ts);
    orch.declare_spokes(startup_order());
    EXPECT_EQ(orch.control("sshd", "stop").code, Errc::NotFound);
    EXPECT_EQ(orch.control("ota", "mask").code, Errc::InvalidArgument);
    plat.fail_unit_start(true);
    EXPECT_FALSE(orch.control("ota", "start").ok());
}

/// @brief start_all requests starts through systemd in dependency order.
TEST(Orchestrator, StartAllRequestsThroughSystemd)
{
    SimulatedPlatform plat;
    ManualTimeSource ts;
    Orchestrator orch(plat, ts);
    orch.declare_spokes(startup_order());
    EXPECT_TRUE(orch.start_all());
    for (const auto& n : startup_order())
    {
        auto active = plat.unit_active("instr-" + n + ".service");
        ASSERT_TRUE(active.ok());
        EXPECT_TRUE(*active) << n;
    }
    EXPECT_EQ(plat.started_units().size(), 9u);
}
