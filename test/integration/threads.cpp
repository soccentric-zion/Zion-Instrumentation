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
 * @file test/integration/threads.cpp
 * @brief everything a gRPC handler, the console, the HQ client and the main loop can call at the same time; run by the thread sanitizer (REQ §12)
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include <gtest/gtest.h>
#include <sys/stat.h>

#include <atomic>

#include "../support/fake_ota_agent.h"
#include "../support/hammer.h"
#include "instr/istate/core.h"
#include "instr/istate/table.h"
#include "instr/platform/simulated.h"

using namespace instr;
using namespace instr_test;

namespace
{
/// @brief Real files without waiting for the disk: these tests are about threads.
struct QuickFs : NativeFileSystem
{
    Error fsync_path(const std::string&) override
    {
        return Error::none();
    }
};

/// @brief istate without its sockets.
///
/// test/tsan.supp drops every report that has a gRPC frame anywhere in it, and
/// every handler runs under one. So the handlers' work is called directly here.
struct Core
{
    TempDir dir;
    QuickFs fs;
    platform::SimulatedPlatform plat;
    SystemTimeSource ts;
    MemorySink sink;
    Logger log{sink, ts};
    std::map<std::string, std::string> defaults;
    std::unique_ptr<istate::IstateCore> core;

    Core()
    {
        istate::IstateOptions o;
        o.pst_root = dir.path + "/pst";
        o.run_dir = dir.path + "/run";
        ::mkdir(o.run_dir.c_str(), 0700);
        core = std::make_unique<istate::IstateCore>(o, fs, plat, ts, log);
        for (const auto& d : istate::startup_order()) defaults[d] = "enabled: true\ninterval: 5\n";
        defaults["istate"] = "enabled: true\n";
        defaults.erase("networkd"); // its settings have rules of their own
        core->set_default_provider([this] { return defaults; });
    }
    ~Core()
    {
        core->shutdown();
    }
};

transport::GenericSpokeMsg message(const std::string& daemon, const std::string& type, const std::string& json)
{
    transport::GenericSpokeMsg m;
    m.daemon = daemon;
    m.type = type;
    m.payload_json = json;
    return m;
}
} // namespace

/// @brief All entry points at once, from before the boot is over.
TEST(Threads, EveryEntryPointAtOnce)
{
    Core c;
    auto& core = *c.core;
    auto table = istate::build_istate_table(&core);
    std::atomic<uint64_t> relayed{0};
    auto answer = [&](const std::string& daemon, const transport::GenericHubMsg& m) {
        ++relayed;
        if (m.has_command && m.command.id() != 0)
        {
            common::Ack a;
            a.set_id(m.command.id());
            a.set_ok(true);
            a.set_json_payload("{}");
            core.on_spoke_ack(daemon, a);
        }
        return true;
    };
    std::vector<std::function<void(int)>> work = {
        [&](int i) { // the main thread: boot, sockets, then the loop
            if (i == 0) core.boot(c.defaults);
            if (i == 1) core.set_relay_fn(answer);
            core.orchestrator().liveness_sweep(0, 5);
            core.tick_changes();
            (void)core.orchestrator().required_live();
            (void)core.budgets().over_warning();
        },
        [&](int) { (void)core.system_info_json(); (void)core.budgets_json(); (void)core.orchestrator().status_json(); },
        [&](int i) {
            common::RegistrationRequest r;
            r.set_daemon(i % 2 ? "monitord" : "telemetry");
            r.set_proto_schema_version(transport::kProtoSchemaVersion);
            r.add_capabilities("x");
            core.on_spoke_registration(r, true);
            auto s = core.orchestrator().spoke("monitord");
            if (s.ok()) (void)std::string((*s)->build_version);
            core.on_spoke_gone("telemetry");
        },
        [&](int i) {
            static const std::vector<std::pair<const char*, const char*>> kinds = {{"config_request", "{}"}, {"pong", "{\"nonce\":1}"}, {"config_ack", "{\"revision\":1,\"applied\":false,\"reason\":\"r\"}"}, {"sample", "{}"}, {"fault", "{}"}, {"alarm", "{\"needs_snapshot\":true}"}, {"tail_line", "{\"source\":\"a\"}"}, {"ota_event", "{}"}, {"batch", "{}"}};
            const auto& k = kinds[size_t(i) % kinds.size()];
            core.on_spoke_msg(message("monitord", k.first, k.second));
        },
        [&](int i) {
            (void)core.config_service().set("monitord", "interval: " + std::to_string(i + 1) + "\n", Origin::Local, true);
            core.config_changed("monitord");
        },
        [&](int) { (void)core.config_service().drift_report_json("monitord"); (void)core.deliver_config("monitord"); (void)core.config_revision("monitord"); },
        [&](int i) {
            if (i % 8 == 3) (void)core.system_reset("a");
            auto files = core.config_snapshot();
            if (files.ok() && !files->empty()) (void)core.restore_config(*files, "1", "b");
        },
        [&](int i) { // the HQ link's side of the outbox, and what the pages show of it
            core.outbox().set_paired(true);
            core.outbox().telemetry("{\"samples\":[{\"metric\":\"m\",\"value\":1}]}");
            (void)core.outbox().read(core.outbox().spool().acked_seq(), 8, 4096);
            if (i % 4 == 0) core.outbox().ack(core.outbox().spool().epoch(), core.outbox().spool().last_seq());
            (void)core.outbox().spool().pending();
            (void)core.outbox().spool().dropped();
        },
        [&](int i) { (void)core.orchestrator().control("backup", i % 2 ? "stop" : "start"); },
        [&](int i) { // a push from HQ
            (void)core.push_config({{"telemetry", "interval: " + std::to_string(i + 1) + "\n"}});
            core.config_service().set_schema("backup", JValue::object());
        },
        [&](int) {
            (void)core.provisioner().identity().serial.size();
            (void)core.provisioner().state();
        },
        [&](int i) { (void)core.on_time_lock(i % 2 ? "gnss" : "ntp", i); },
        [&](int) {
            for (const char* op : {"status", "time-policy", "system-info", "spokes"}) (void)table.dispatch(op, "{}");
        },
        [&](int) { (void)core.call_spoke("ota", "status", JValue::object(), 1); (void)core.ops().updating(); },
        [&](int i) {
            const int id = core.tail_fanout().subscribe([](const std::string&) {});
            (void)core.timeline().events().size();
            (void)core.audit().entries().size();
            core.audit().append("x", "y", "z", std::to_string(i), core.clock());
            core.audit().persist();
            core.tail_fanout().unsubscribe(id);
        },
    };
    hammer(work, 25);
    EXPECT_GT(relayed, 0u);
}

/// @brief However deliveries overlap, the last document a daemon gets is the stored one.
TEST(Threads, TheLastDeliveryIsTheStoredDocument)
{
    Core c;
    auto& core = *c.core;
    core.boot(c.defaults);
    std::mutex mu;
    std::string last;
    core.set_relay_fn([&](const std::string& daemon, const transport::GenericHubMsg& m) {
        if (daemon != "monitord" || !m.has_config) return true;
        std::lock_guard<std::mutex> lk(mu);
        last = m.config.yaml();
        return true;
    });
    for (int round = 0; round < 10; ++round)
    {
        std::vector<std::function<void(int)>> work;
        for (int t = 0; t < 4; ++t)
            work.push_back([&, t, round](int i) {
                (void)core.config_service().set("monitord", "interval: " + std::to_string(round * 100 + t * 10 + i + 1) + "\n", Origin::Local, true);
                core.config_changed("monitord");
            });
        hammer(work, 5);
        ASSERT_EQ(last, core.config_service().get("monitord")->to_yaml()) << "round " << round;
    }
}

/// @brief A restore never mixes with a change made at the same moment.
TEST(Threads, RestoreAndChangeDoNotMix)
{
    Core c;
    auto& core = *c.core;
    core.boot(c.defaults);
    const auto files = core.config_snapshot();
    ASSERT_TRUE(files.ok());
    std::atomic<int> refused{0};
    hammer({[&](int) { if (!core.restore_config(*files, "1", "a").ok()) ++refused; },
            [&](int i) { (void)core.config_service().set("monitord", "interval: " + std::to_string(i + 1) + "\n", Origin::Local, true); },
            [&](int) {
                // Never half: a daemon without its document, or one that does not match its checksum.
                auto doc = core.config_service().get("monitord");
                if (!doc.ok() || !doc->has("interval")) ++refused;
            }},
           40);
    EXPECT_EQ(refused, 0);
}
