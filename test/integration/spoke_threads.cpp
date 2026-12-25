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
 * @file test/integration/spoke_threads.cpp
 * @brief the threads of each spoke daemon at once: ctrl socket, istate channel, timers; run by the thread sanitizer (REQ §12)
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include <gtest/gtest.h>
#include <sys/stat.h>

#include "../support/fake_ota_agent.h"
#include "../support/hammer.h"
#include "instr/alarms/daemon.h"
#include "instr/faults/daemon.h"
#include "instr/hardware/daemon.h"
#include "instr/logmanager/daemon.h"
#include "instr/monitord/table.h"
#include "instr/monitord/transport.h"
#include "instr/networkd/daemon.h"
#include "instr/platform/simulated.h"
#include "instr/telemetry/daemon.h"

using namespace instr;
using namespace instr_test;

// As in threads.cpp the work of the handlers is called directly: below a gRPC
// frame test/tsan.supp would hide the race.

namespace
{
ConfigDocument document(const std::string& yaml)
{
    auto d = ConfigDocument::parse(yaml, JValue::object(), "test");
    EXPECT_TRUE(d.ok()) << d.error.str();
    return *d;
}

/// @brief Every command that takes no argument, as the ctrl socket and HQ send them.
void ask(const CommandTable& t, const std::vector<const char*>& ops)
{
    for (const char* op : ops)
    {
        const auto r = t.dispatch(op, "{}");
        EXPECT_TRUE(r.ok) << op << ": " << r.error_message;
    }
}

std::string repo_file(const std::string& path)
{
    NativeFileSystem fs;
    auto text = fs.read(std::string(REPO_ROOT) + "/" + path);
    EXPECT_TRUE(text.ok()) << path;
    return text.ok() ? *text : "";
}
} // namespace

/// @brief faults: settings, rules and questions arrive while the kernel log is followed.
TEST(SpokeThreads, Faults)
{
    faults::FaultsCore core;
    const std::string rules = repo_file("catalog/fault-rules.yaml");
    ASSERT_TRUE(core.load_rules(rules).ok());
    const auto table = faults::build_faults_table(&core);
    std::atomic<uint64_t> sent{0}, retuned{0};
    hammer({[&](int i) { EXPECT_TRUE(core.apply_config(document("max_events_per_s: " + std::to_string(i % 3 * 100) + "\n")).ok()); },
            [&](int i) { (void)core.feed({"Out of memory: Killed process " + std::to_string(i) + " (app)", "noise"}, uint64_t(i) * 1'000'000'000ull, false); },
            [&](int) { (void)table.dispatch("test-line", "{\"line\":\"Out of memory: Killed process 1 (x)\"}"); },
            [&](int i) { if (i % 10 == 0) { EXPECT_TRUE(core.load_rules(rules).ok()); } },
            [&](int) { ask(table, {"stats", "rules-list"}); (void)core.config().poll_interval_s; (void)core.rules_text().size(); },
            [&](int) {
                core.set_sink([&](const faults::FaultRecord&) { ++sent; });
                core.set_config_listener([&](const faults::FaultsConfig&) { (void)core.config(); ++retuned; });
            }},
           60);
    EXPECT_GT(sent, 0u);
    EXPECT_GT(retuned, 0u);
}

/// @brief alarms: raised and cleared by applications while the sweep promotes and saves.
TEST(SpokeThreads, Alarms)
{
    TempDir dir;
    NativeFileSystem fs;
    SystemTimeSource ts;
    alarms::AlarmsCore core(fs, dir.path + "/active.db", ts);
    auto entries = alarms::load_catalog_entries(repo_file("catalog/alarms.yaml"));
    ASSERT_TRUE(entries.ok());
    ASSERT_GE(entries->size(), 4u);
    core.manager().merge_catalog(*entries);
    const auto table = alarms::build_alarms_table(&core);
    std::atomic<uint64_t> events{0};
    core.set_spoke_sink([&](const alarms::AlarmStateEvent&) { ++events; });
    auto cycle = [&](size_t which) {
        const uint32_t id = (*entries)[which].id;
        EXPECT_TRUE(core.manager().raise(id, "app", "text").ok());
        EXPECT_TRUE(core.manager().acknowledge(id).ok());
        EXPECT_TRUE(core.manager().clear(id, "app").ok());
    };
    hammer({[&](int) { cycle(0); }, [&](int) { cycle(1); }, [&](int i) { cycle(2 + size_t(i) % 2); },
            [&](int) { (void)core.manager().escalation_sweep(ts.mono_ns()); EXPECT_TRUE(core.manager().save().ok()); },
            [&](int) {
                ask(table, {"list", "escalation-policy-get", "escalation-sweep"});
                EXPECT_LE(core.manager().active().size(), 4u);
                (void)core.manager().find(1);
            },
            [&](int) { EXPECT_TRUE(table.dispatch("escalation-policy-set", "{\"json\":\"[{\\\"promote_after_s\\\":1}]\"}").ok); core.manager().merge_catalog(*entries); },
            [&](int i) {
                EXPECT_TRUE(core.apply_config(document(i % 2 ? "snapshot_on_critical: true\n" : "snapshot_on_critical: false\n")).ok());
                core.set_config_listener([&](const alarms::AlarmsCore::Config&) { (void)core.config(); });
                (void)core.config().enabled;
            }},
           60);
    EXPECT_TRUE(core.manager().active().empty());
    EXPECT_GE(events, 3u * 3 * 60);
}

/// @brief monitord: the sampler, `sample-once` and new settings.
TEST(SpokeThreads, Monitord)
{
    platform::SimulatedPlatform plat;
    SystemTimeSource ts;
    monitord::MonitorCore core(plat, ts);
    const auto table = monitord::build_monitor_table(&core);
    hammer({[&](int) { (void)core.sample_once(); }, [&](int) { ask(table, {"status", "sample-once", "wear"}); },
            [&](int) { EXPECT_TRUE(table.dispatch("set-interval", "{\"class\":\"cpu\",\"seconds\":2}").ok); (void)core.sampler().interval_for("cpu"); },
            [&](int i) { EXPECT_TRUE(core.apply_config(document("interval: " + std::to_string(i + 1) + "\n")).ok()); },
            [&](int) {
                core.set_config_listener([&](const monitord::MonitorCore::Config&) { (void)core.config(); });
                core.set_emit([](const monitord::MonitorSample&) {});
                (void)core.config().interval;
                (void)core.window().size();
            }},
           60);
}

/// @brief hardware: scheduled checks and checks on demand.
TEST(SpokeThreads, Hardware)
{
    platform::SimulatedPlatform plat;
    SystemTimeSource ts;
    platform::DeviceDescriptor board;
    for (const char* name : {"led-a", "led-b", "led-c"})
    {
        platform::DeviceSpec d;
        d.name = name;
        d.kind = "led";
        d.controls = {"led_set"};
        platform::DeviceCheck c;
        c.name = "blink";
        c.op = "led_blink_ack";
        d.checks = {c};
        board.devices.push_back(d);
    }
    hardware::HardwareCore core(plat, ts, board);
    const auto table = hardware::build_hardware_table(&core);
    hammer({[&](int) { for (const auto& r : core.manager().due_checks(ts.mono_ns())) core.emit(r); },
            [&](int) { ask(table, {"list-devices", "check-all"}); EXPECT_TRUE(table.dispatch("check", "{\"device\":\"led-a\"}").ok); },
            [&](int) { EXPECT_TRUE(table.dispatch("periodic-interval", "{\"seconds\":1}").ok); },
            [&](int i) {
                core.set_config_listener([&](const hardware::HardwareCore::Config& c) { core.manager().set_periodic_interval_s(c.periodic_check_interval_s); });
                EXPECT_TRUE(core.apply_config(document("periodic_check_interval_s: " + std::to_string(i) + "\n")).ok());
            }},
           60);
}

/// @brief logmanager: collection, retention and questions while the sources change.
TEST(SpokeThreads, Logmanager)
{
    TempDir dir;
    NativeFileSystem fs;
    platform::SimulatedPlatform plat;
    SystemTimeSource ts;
    MemorySink sink;
    Logger log{sink, ts};
    fs.mkdirs(dir.path + "/logs");
    logmanager::LogCore core(fs, dir.path + "/logs", ts);
    const std::string app = dir.path + "/app.log";
    auto sources = [&](int n) {
        std::string y = "sources:\n";
        for (int i = 0; i <= n % 4; ++i) y += "  - {name: app" + std::to_string(i) + ", kind: app, path: " + app + ", level: INFO}\n";
        return document(y);
    };
    ASSERT_TRUE(core.apply_config(sources(3)).ok());
    const auto table = logmanager::build_log_table(&core);
    logmanager::LogCollector collector(&core, &plat, &fs, &ts, &log);
    hammer({[&](int i) { fs.write(app, "INFO line " + std::to_string(i) + "\n", true); (void)collector.poll(); },
            [&](int i) { EXPECT_TRUE(core.apply_config(sources(i)).ok()); },
            [&](int) { (void)core.store().enforce_retention(ts.mono_ns()); },
            [&](int) {
                ask(table, {"sources", "tail", "stats", "bundle-list"});
                EXPECT_TRUE(table.dispatch("level-set", "{\"source\":\"app0\",\"level\":\"DEBUG\"}").ok);
                (void)core.config().enabled;
            },
            [&](int i) {
                core.set_config_listener([&](const logmanager::LogCore::Config&) { (void)core.config(); });
                core.set_bulk_socket_path("/run/bulk-of-this-daemon-" + std::to_string(i));
                (void)core.bulk_socket_path().size();
                if (i % 10) return;
                const auto r = table.dispatch("bundle-create", "{\"sources\":\"app0\"}");
                EXPECT_TRUE(r.ok) << r.error_message;
            }},
           60);
    EXPECT_GT(collector.lines_collected(), 0u);
}

/// @brief telemetry: samples, flushes and new settings.
TEST(SpokeThreads, Telemetry)
{
    SystemTimeSource ts;
    telemetry::TelemetryCore core(ts);
    const auto table = telemetry::build_telemetry_table(&core);
    hammer({[&](int i) { (void)core.ingest_relayed("cpu.util", i, "percent", {}); }, [&](int) { (void)core.flush(); (void)core.take_unsent(); },
            [&](int i) { (void)core.register_metric("app.m" + std::to_string(i), "count", "counter", "app"); }, [&](int) { for (const auto* c : table.all()) if (c->args.empty()) (void)table.dispatch(c->op, "{}"); },
            [&](int i) {
                core.set_config_listener([&](const telemetry::TelemetryCore::Config&) { (void)core.config(); });
                EXPECT_TRUE(core.apply_config(document("interval: " + std::to_string(i + 1) + "\n")).ok());
                (void)core.config().health_inputs.size();
            }},
           60);
}

/// @brief networkd: settings arrive while windows are swept and links probed.
TEST(SpokeThreads, Networkd)
{
    platform::SimulatedPlatform plat;
    SystemTimeSource ts;
    networkd::NetworkdCore core(plat, ts);
    const auto table = networkd::build_networkd_table(&core);
    const std::string settings = repo_file("system/defaults/networkd/config.yaml");
    hammer({[&](int) { EXPECT_TRUE(core.apply_config(document(settings)).ok()); }, [&](int) { (void)core.sweep_remote_access(); (void)core.probe_connectivity(); },
            [&](int) { ask(table, {"status"}); (void)core.config().enabled; (void)core.ranking(); }, [&](int) { (void)core.open_ssh("op", 60); (void)core.close_ssh(); },
            [&](int) {
                core.set_config_listener([&](const networkd::NetworkdCore::Config&) { (void)core.config(); });
                core.set_event_sink([](const std::string&, const std::string&) {});
            }},
           60);
}
