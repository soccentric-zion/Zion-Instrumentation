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
 * @file test/integration/hq_session.cpp
 * @brief istate and HQ together: pairing over the Configuration API, reports from real daemons arriving, and HQ's commands.
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <fstream>

#include <grpcpp/grpcpp.h>
#include <unistd.h>

#include "instr/backup/daemon.h"
#include "instr/faults/daemon.h"
#include "instr/istate/hq_client.h"
#include "instr/istate/hubs.h"
#include "instr/platform/simulated.h"
#include "instr/telemetry/daemon.h"
#include "support/fake_hq.h"
#include "support/signer.h"

using namespace instr;
using namespace instr::istate;
using instr_test::FakeHq;
using instr_test::TestCa;
namespace agent = zionhq::agent;

namespace
{

template <typename Fn> bool wait_for(Fn f, double seconds = 15)
{
    const auto until = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
    while (!f())
    {
        if (std::chrono::steady_clock::now() > until) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return true;
}

struct HqFixture : ::testing::Test
{
    TestCa ca;
    FakeHq hq{ca.issue()};
    NativeFileSystem fs;
    platform::SimulatedPlatform plat;
    SystemTimeSource ts;
    MemorySink sink;
    Logger log{sink, ts};
    std::string dir;
    std::unique_ptr<IstateCore> core;
    std::vector<std::unique_ptr<grpc::Service>> services;
    std::unique_ptr<HubServer> server;
    std::unique_ptr<HqClient> client;
    std::unique_ptr<istate::ConfigurationApi::Stub> ui;

    void SetUp() override
    {
        std::string t = std::string(::access("/dev/shm", W_OK) == 0 ? "/dev/shm" : "/tmp") + "/zp-hq-XXXXXX";
        ASSERT_NE(::mkdtemp(t.data()), nullptr);
        dir = t;
        fs.mkdirs(dir + "/run");
        ASSERT_TRUE(fs.write(dir + "/os-release", "ID=zion\nVERSION=\"2.1 (rel)\"\nVERSION_ID=2.1\n").ok());
        hq.pairing_errors["good"] = "";
        platform::FactoryIdentity id;
        id.serial = "SN-7";
        id.board_variant = "kr260";
        id.valid = true;
        plat.set_factory_identity(id);
        core_schemas = [this](const std::string& d) { return load_schema_text(*fs.read(std::string(REPO_ROOT) + "/schemas/" + d + ".schema.json")); };
        boot();
    }
    std::function<Result<JValue>(const std::string&)> core_schemas;
    void boot()
    {
        IstateOptions o;
        o.pst_root = dir + "/pst";
        o.run_dir = dir + "/run";
        core = std::make_unique<IstateCore>(o, fs, plat, ts, log);
        core->set_default_provider([] { return defaults(); });
        core->config_backup().set_schemas(core_schemas);
        server = build_hub_server(*core, dir + "/run", &services);
        ASSERT_NE(server, nullptr);
        HqClient::Options h;
        h.timing.backoff_base_s = 0.05;
        h.timing.backoff_max_s = 0.2;
        h.os_release = dir + "/os-release";
        h.transfer.attempts = 2;
        h.transfer.backoff_base_s = 0.05;
        client = std::make_unique<HqClient>(*core, h);
        core->boot(defaults());
        client->start();
        ui = istate::ConfigurationApi::NewStub(grpc::CreateChannel(transport::uds_target(dir + "/run/configuration.sock"), grpc::InsecureChannelCredentials()));
    }
    void shut_down()
    {
        ui.reset();
        client.reset();
        server.reset();
        services.clear();
        core->shutdown();
        core.reset();
    }
    void TearDown() override
    {
        shut_down();
        fs.remove(dir, true);
    }
    static std::map<std::string, std::string> defaults()
    {
        std::map<std::string, std::string> d;
        for (const char* x : {"istate", "networkd", "monitord", "hardware", "faults", "alarms", "logmanager", "telemetry", "ota", "backup"}) d[x] = "enabled: true\n";
        d["ota"] = *NativeFileSystem().read(std::string(REPO_ROOT) + "/system/defaults/ota/config.yaml");
        d["backup"] = *NativeFileSystem().read(std::string(REPO_ROOT) + "/system/defaults/backup/config.yaml");
        d["faults"] += "poll_interval_s: 0.2\n";
        d["telemetry"] += "interval: 0.5\n";
        return d;
    }
    istate::PairHqReply pair(const std::string& token)
    {
        grpc::ClientContext ctx;
        istate::PairHqRequest req;
        req.set_endpoint(hq.endpoint());
        req.set_pairing_token(token);
        req.set_ca_pem(ca.pem());
        req.set_actor("operator");
        istate::PairHqReply rep;
        const auto s = ui->PairHq(&ctx, req, &rep);
        EXPECT_TRUE(s.ok()) << s.error_message();
        return rep;
    }
    istate::HqLinkStatus link()
    {
        grpc::ClientContext ctx;
        istate::HqLinkStatus rep;
        const auto s = ui->GetHqLink(&ctx, {}, &rep);
        EXPECT_TRUE(s.ok()) << s.error_message();
        return rep;
    }
    void pair_and_connect()
    {
        const auto r = pair("good");
        ASSERT_TRUE(r.ok()) << r.error();
        ASSERT_TRUE(wait_for([&] { return link().state() == "online"; }));
    }
    /// @brief Stored frames that satisfy @p f.
    template <typename F> size_t count(F f)
    {
        std::lock_guard<std::mutex> lk(hq.mu);
        size_t n = 0;
        for (const auto& kv : hq.stored) n += f(kv.second) ? 1 : 0;
        return n;
    }
    /// @brief Acks received for a command.
    std::vector<agent::CommandAck> acks(const std::string& id)
    {
        std::vector<agent::CommandAck> out;
        std::lock_guard<std::mutex> lk(hq.mu);
        for (const auto& kv : hq.stored)
            if (kv.second.has_command_ack() && kv.second.command_ack().command_id() == id) out.push_back(kv.second.command_ack());
        return out;
    }
    static agent::ServerFrame command(const std::string& id)
    {
        agent::ServerFrame f;
        f.mutable_command()->set_command_id(id);
        return f;
    }
};

} // namespace

TEST_F(HqFixture, PairStatusUnpairOverTheConfigurationApi)
{
    EXPECT_EQ(link().state(), "unpaired");
    const auto bad = pair("wrong");
    EXPECT_FALSE(bad.ok());
    EXPECT_EQ(bad.error_code(), "token-invalid");
    pair_and_connect();
    EXPECT_EQ(pair("good").error_code(), "already-paired");
    EXPECT_EQ(link().endpoint(), hq.endpoint());
    EXPECT_EQ(link().device_id(), "device-1");
    agent::DeviceIdentity id;
    ASSERT_TRUE(hq.wait([&] {
        for (const auto& f : hq.live)
            if (f.has_identity()) id = f.identity();
        return !id.serial().empty();
    }));
    EXPECT_EQ(id.serial(), "SN-7");
    EXPECT_EQ(id.board(), "kr260");
    EXPECT_EQ(id.os_version(), "2.1");
    EXPECT_FALSE(id.boot_id().empty());

    grpc::ClientContext ctx;
    common::Ack ack;
    ASSERT_TRUE(ui->UnpairHq(&ctx, {}, &ack).ok());
    EXPECT_TRUE(ack.ok());
    EXPECT_EQ(link().state(), "unpaired");
    EXPECT_EQ(link().spool_pending(), 0u);
}

/// @brief The real daemons, their real sockets, and HQ at the end (G17).
TEST_F(HqFixture, ReportsOfRealDaemonsReachHq)
{
    faults::FaultsCore fault_core;
    CommandTable fault_table = faults::build_faults_table(&fault_core);
    faults::FaultsSpoke fault_spoke(&fault_core, &log, &fault_table, transport::uds_target(dir + "/run/faults.sock"), "1.0.0");
    fault_core.set_sink([&](const faults::FaultRecord& r) { fault_spoke.send_fault(r); });
    auto rules = fs.read(std::string(REPO_ROOT) + "/catalog/fault-rules.yaml");
    ASSERT_TRUE(rules.ok());
    ASSERT_TRUE(fault_core.load_rules(*rules).ok());
    fault_spoke.start();
    telemetry::TelemetryCore tel_core(ts);
    CommandTable tel_table = telemetry::build_telemetry_table(&tel_core);
    telemetry::TelemetrySpoke tel_spoke(&tel_core, &log, &tel_table, transport::uds_target(dir + "/run/telemetry.sock"), "1.0.0");
    tel_spoke.start();
    // The daemon's own timer, see its main().
    PeriodicWorker flusher("telemetry-flush", 0.2, [&] {
        tel_core.flush();
        tel_spoke.send_unsent();
    });
    flusher.start();
    ASSERT_TRUE(wait_for([&] { return fault_spoke.registered() && tel_spoke.registered(); }));

    // Before pairing: kept.
    ASSERT_FALSE(fault_core.feed({"EDAC MC0: 1 UE memory read error on DIMM_A1"}, ts.mono_ns(), false).empty());
    ASSERT_TRUE(wait_for([&] { return core->outbox().spool().pending() > 0; }));
    pair_and_connect();
    EXPECT_TRUE(wait_for([&] { return count([](const FakeHq::AgentFrame& f) { return f.has_fault_event() && f.fault_event().message().find("DIMM_A1") != std::string::npos; }) == 1; }));

    transport::GenericSpokeMsg sample;
    sample.daemon = "monitord";
    sample.type = "sample";
    sample.payload_json = "{\"metric\":\"cpu.util\",\"value\":42,\"tags\":{\"core\":\"0\"}}";
    sample.ts.set_mono_ns(ts.mono_ns());
    core->on_spoke_msg(sample);
    EXPECT_TRUE(wait_for([&] {
        return count([](const FakeHq::AgentFrame& f) {
                   for (const auto& s : f.telemetry_batch().samples())
                       if (s.metric() == "cpu.util" && s.value() == 42) return true;
                   return false;
               }) > 0;
    }));
    EXPECT_TRUE(hq.wait([&] {
        for (const auto& f : hq.live)
            if (f.has_health() && f.health().score() > 0) return true;
        return false;
    }));
    EXPECT_GT(count([](const FakeHq::AgentFrame& f) { return f.has_event_batch() && f.event_batch().events(0).kind() == "boot"; }), 0u);
    flusher.stop();
    tel_spoke.stop();
    fault_spoke.stop();
}

TEST_F(HqFixture, RefusedCommandsAreAnsweredOnceEachTime)
{
    pair_and_connect();
    auto expired = command("late");
    expired.mutable_command()->mutable_factory_reset();
    expired.mutable_command()->set_expires_at_unix_ms(ts.wall_ns() / 1'000'000 - 1000);
    hq.send(expired);
    ASSERT_TRUE(wait_for([&] { return acks("late").size() == 1; }));
    EXPECT_FALSE(acks("late")[0].success());
    EXPECT_EQ(acks("late")[0].error(), "expired");
    hq.send(expired); // HQ did not get the first answer
    ASSERT_TRUE(wait_for([&] { return acks("late").size() == 2; }));
    EXPECT_EQ(link().state(), "online");

    auto update = command("update:0b0e7c1e-6f0a-4c39-9d0a-3f1d2c4b5a69:1");
    update.mutable_command()->mutable_apply_update()->set_artifact_download_url("https://example.invalid/x");
    hq.send(update);
    ASSERT_TRUE(wait_for([&] { return acks("update:0b0e7c1e-6f0a-4c39-9d0a-3f1d2c4b5a69:1").size() == 1; }));
    EXPECT_NE(acks("update:0b0e7c1e-6f0a-4c39-9d0a-3f1d2c4b5a69:1")[0].error().find("checksum"), std::string::npos) << acks("update:0b0e7c1e-6f0a-4c39-9d0a-3f1d2c4b5a69:1")[0].error();
}

/// @brief A backup travels to storage and back, encrypted, through HQ's addresses.
TEST_F(HqFixture, BackupAndRestoreOrderedByHq)
{
    instr_test::HttpsServer storage(ca.issue());
    fs.mkdirs(dir + "/pst/backup");
    backup::BackupCore backups(fs, dir + "/pst/backup", ts);
    CommandTable table = backup::build_backup_table(&backups);
    backup::BackupSpoke spoke(&backups, &log, &table, transport::uds_target(dir + "/run/backup.sock"), "test");
    const auto set = [&](const char* v) { ASSERT_TRUE(core->config_service().set("ota", std::string("min_version: ") + v + "\n", Origin::Local, false).ok); };
    const auto mark = [&] { return core->config_service().get("ota")->get_string("min_version"); };
    set("1.2.3");
    pair_and_connect();
    {
        std::lock_guard<std::mutex> lk(hq.mu);
        hq.upload_url = storage.url("/bucket/backup?sig=1");
    }
    auto take = command("backup:0b0e7c1e-6f0a-4c39-9d0a-3f1d2c4b5a69");
    take.mutable_command()->mutable_take_backup_now();
    hq.send(take);
    std::this_thread::sleep_for(std::chrono::milliseconds(300)); // the daemon comes up after the command
    EXPECT_TRUE(acks("backup:0b0e7c1e-6f0a-4c39-9d0a-3f1d2c4b5a69").empty());
    spoke.start();
    ASSERT_TRUE(wait_for([&] { return acks("backup:0b0e7c1e-6f0a-4c39-9d0a-3f1d2c4b5a69").size() == 1; }));
    ASSERT_TRUE(acks("backup:0b0e7c1e-6f0a-4c39-9d0a-3f1d2c4b5a69")[0].success()) << acks("backup:0b0e7c1e-6f0a-4c39-9d0a-3f1d2c4b5a69")[0].error();
    const std::string archive = storage.get("/bucket/backup?sig=1");
    EXPECT_GT(archive.size(), 100u);
    EXPECT_EQ(archive.find("1.2.3"), std::string::npos);
    agent::LogUploadRequest asked;
    EXPECT_TRUE(hq.wait([&] {
        for (const auto& f : hq.live)
            if (f.has_log_upload_request()) asked = f.log_upload_request();
        return !asked.command_id().empty();
    }));
    EXPECT_EQ(asked.command_id(), "backup:0b0e7c1e-6f0a-4c39-9d0a-3f1d2c4b5a69");
    EXPECT_EQ(asked.size_bytes_estimate(), int64_t(archive.size()));

    set("9.9.9");
    auto restore = command("restore:0b0e7c1e-6f0a-4c39-9d0a-3f1d2c4b5a69:1");
    restore.mutable_command()->mutable_restore()->set_backup_download_url(storage.url("/bucket/backup?sig=1"));
    hq.send(restore);
    ASSERT_TRUE(wait_for([&] { return acks("restore:0b0e7c1e-6f0a-4c39-9d0a-3f1d2c4b5a69:1").size() == 1; }));
    ASSERT_TRUE(acks("restore:0b0e7c1e-6f0a-4c39-9d0a-3f1d2c4b5a69:1")[0].success()) << acks("restore:0b0e7c1e-6f0a-4c39-9d0a-3f1d2c4b5a69:1")[0].error();
    EXPECT_EQ(mark(), "1.2.3");
    set("8.8.8");
    hq.send(restore); // delivered twice: answered twice, restored once
    ASSERT_TRUE(wait_for([&] { return acks("restore:0b0e7c1e-6f0a-4c39-9d0a-3f1d2c4b5a69:1").size() == 2; }));
    EXPECT_EQ(mark(), "8.8.8");

    restore = command("restore:0b0e7c1e-6f0a-4c39-9d0a-3f1d2c4b5a69:2");
    restore.mutable_command()->mutable_restore()->set_backup_download_url(storage.url("/bucket/missing"));
    hq.send(restore);
    ASSERT_TRUE(wait_for([&] { return acks("restore:0b0e7c1e-6f0a-4c39-9d0a-3f1d2c4b5a69:2").size() == 1; }));
    EXPECT_FALSE(acks("restore:0b0e7c1e-6f0a-4c39-9d0a-3f1d2c4b5a69:2")[0].success());
    const auto left = fs.list_dir(dir + "/pst/state/istate/transfers");
    ASSERT_TRUE(left.ok());
    EXPECT_TRUE((*left).empty());
    spoke.stop();
}

TEST_F(HqFixture, ConfigurationPushedByHqIsAppliedAndReported)
{
    instr_test::Signer signer;
    hq.signing_key = signer.public_key;
    pair_and_connect();
    agent::ConfigPayload p;
    p.set_device_id("device-1");
    p.set_revision(4);
    (*p.mutable_daemon_yaml())["ota"] = "min_version: 3.0.0\n";
    agent::ServerFrame f;
    f.mutable_config_push()->set_payload(p.SerializeAsString());
    f.mutable_config_push()->set_signature(signer.sign(f.config_push().payload()));
    hq.send(f);
    EXPECT_TRUE(wait_for([&] { return count([](const FakeHq::AgentFrame& a) { return a.has_config_report() && a.config_report().revision() == 4 && a.config_report().result() == agent::ConfigReport::APPLIED; }) == 1; }));
    EXPECT_EQ(core->config_service().get("ota")->get_string("min_version"), "3.0.0");
    EXPECT_EQ(client->status().config_revision, 4u);
}

/// @brief A system reset with the shipped script: settings and state go, the pairing and HQ's reporting go on.
TEST_F(HqFixture, SystemResetKeepsReporting)
{
    instr_test::Signer signer;
    hq.signing_key = signer.public_key;
    pair_and_connect();
    const auto push = [&] {
        agent::ConfigPayload p;
        p.set_device_id("device-1");
        p.set_revision(4);
        (*p.mutable_daemon_yaml())["ota"] = "min_version: 3.0.0\n";
        agent::ServerFrame f;
        f.mutable_config_push()->set_payload(p.SerializeAsString());
        f.mutable_config_push()->set_signature(signer.sign(f.config_push().payload()));
        hq.send(f);
        EXPECT_TRUE(wait_for([&] { return client->status().config_revision == 4u; }));
    };
    push();
    ASSERT_TRUE(core->config_service().set("monitord", "interval: 77\n", Origin::Local, true).ok);
    ASSERT_TRUE(wait_for([&] { return link().spool_pending() == 0; }));
    ASSERT_TRUE(fs.mkdirs(dir + "/pst/state/logs").ok());
    ASSERT_TRUE(fs.write(dir + "/pst/state/logs/a.log", "x").ok());
    const auto reported = [&] { return count([](const FakeHq::AgentFrame& f) { return f.has_event_batch() && f.event_batch().events(0).detail_json().find("\"reset\":\"system\"") != std::string::npos; }); };

    ASSERT_TRUE(core->system_reset("operator").ok());
    shut_down();
    ASSERT_EQ(std::system((std::string(REPO_ROOT) + "/system/libexec/instr-factory-reset " + dir + "/pst").c_str()), 0);
    EXPECT_FALSE(fs.exists(dir + "/pst/state/logs/a.log"));
    EXPECT_EQ(reported(), 0u);
    boot();
    EXPECT_NE(link().state(), "unpaired");
    EXPECT_EQ(core->config_service().get("monitord")->to_yaml().find("77"), std::string::npos);
    EXPECT_NE(core->config_service().get("ota")->get_string("min_version"), "3.0.0");
    EXPECT_EQ(client->status().config_revision, 0u); // so HQ sends it again
    EXPECT_TRUE(wait_for([&] { return reported() == 1; }));
    EXPECT_TRUE(wait_for([&] { return link().state() == "online" && link().spool_pending() == 0; }));
    const auto audit = core->audit().entries();
    EXPECT_EQ(std::count_if(audit.begin(), audit.end(), [](const auto& e) { return e.action == "reset" && e.actor == "operator"; }), 1);
    push();
    EXPECT_EQ(core->config_service().get("ota")->get_string("min_version"), "3.0.0");
    shut_down();
    boot();
    EXPECT_EQ(client->status().config_revision, 4u); // said and asked for once only
    const auto later = core->audit().entries();
    EXPECT_EQ(std::count_if(later.begin(), later.end(), [](const auto& e) { return e.action == "reset"; }), 1);
}

TEST_F(HqFixture, FactoryResetIsOrderedAndAnsweredBeforeTheRestart)
{
    pair_and_connect();
    auto reset = command("factory_reset:0b0e7c1e-6f0a-4c39-9d0a-3f1d2c4b5a69");
    reset.mutable_command()->mutable_factory_reset();
    hq.send(reset);
    ASSERT_TRUE(wait_for([&] { return acks("factory_reset:0b0e7c1e-6f0a-4c39-9d0a-3f1d2c4b5a69").size() == 1; }));
    EXPECT_TRUE(acks("factory_reset:0b0e7c1e-6f0a-4c39-9d0a-3f1d2c4b5a69")[0].success()) << acks("factory_reset:0b0e7c1e-6f0a-4c39-9d0a-3f1d2c4b5a69")[0].error();
    EXPECT_TRUE(core->pst().factory_reset_ordered());
    const auto restarted = [&] {
        const auto& units = plat.started_units();
        return std::find(units.begin(), units.end(), "reboot.target") != units.end();
    };
    EXPECT_FALSE(restarted()); // the answer went first
    EXPECT_TRUE(wait_for([&] {
        core->ops().tick();
        return restarted();
    }));
}

/// @brief istate dies with frames and a pairing on disk; the next run carries on.
TEST_F(HqFixture, NextRunContinuesWithTheSameHq)
{
    pair_and_connect();
    ASSERT_TRUE(wait_for([&] { return link().spool_pending() == 0; }));
    hq.stop();
    transport::GenericSpokeMsg alarm;
    alarm.daemon = "alarms";
    alarm.type = "alarm";
    alarm.payload_json = "{\"alarm_id\":271908865,\"action\":\"raise\",\"severity\":3,\"owner\":\"monitord\",\"additional_text\":\"91 C\"}";
    core->on_spoke_msg(alarm);
    shut_down();
    hq.start();
    boot();
    EXPECT_TRUE(wait_for([&] { return count([](const FakeHq::AgentFrame& f) { return f.has_alarm_event() && f.alarm_event().text() == "91 C"; }) == 1; }));
}
