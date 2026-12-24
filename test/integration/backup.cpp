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
 * @file test/integration/backup.cpp
 * @brief backup and restore end to end: istate and the backup daemon over real sockets and files (REQ §7.10, §12)
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include <gtest/gtest.h>
#include <sys/stat.h>

#include "../support/fake_ota_agent.h"
#include "instr/backup/daemon.h"
#include "instr/istate/hubs.h"
#include "instr/platform/simulated.h"

using namespace instr;
using namespace instr_test;

namespace
{
struct BackupStack : ::testing::Test
{
    TempDir dir;
    NativeFileSystem fs;
    platform::SimulatedPlatform plat;
    ManualTimeSource ts;
    MemorySink sink;
    Logger log{sink, ts};
    std::unique_ptr<istate::IstateCore> core;
    std::vector<std::unique_ptr<grpc::Service>> services;
    std::unique_ptr<istate::HubServer> server;
    std::unique_ptr<backup::BackupCore> backups;
    CommandTable table;
    std::unique_ptr<backup::BackupSpoke> spoke;

    void SetUp() override
    {
        ::mkdir((dir.path + "/run").c_str(), 0700);
        istate::IstateOptions o;
        o.pst_root = dir.path + "/pst";
        o.run_dir = dir.path + "/run";
        core = std::make_unique<istate::IstateCore>(o, fs, plat, ts, log);
        std::map<std::string, std::string> defaults;
        for (const char* d : {"istate", "networkd", "ota", "backup"}) defaults[d] = *fs.read(std::string(REPO_ROOT) + "/system/defaults/" + d + "/config.yaml");
        core->set_default_provider([defaults] { return defaults; });
        core->config_backup().set_schemas([this](const std::string& d) { return load_schema_text(*fs.read(std::string(REPO_ROOT) + "/schemas/" + d + ".schema.json")); });
        server = istate::build_hub_server(*core, o.run_dir, &services);
        core->boot(defaults);
        fs.mkdirs(o.pst_root + "/backup");
        backups = std::make_unique<backup::BackupCore>(fs, o.pst_root + "/backup", ts);
        table = backup::build_backup_table(backups.get());
        spoke = std::make_unique<backup::BackupSpoke>(backups.get(), &log, &table, "unix:" + o.run_dir + "/backup.sock", "test");
        spoke->start();
        ASSERT_TRUE(wait_until([this] { return spoke->config_revision() > 0; }));
    }
    void TearDown() override
    {
        core->shutdown();
        server->Shutdown(std::chrono::system_clock::now() + std::chrono::milliseconds(200));
        spoke->stop();
        server->Wait();
    }
    void set_min_version(const std::string& v)
    {
        auto r = core->config_service().set("ota", "min_version: " + v + "\n", Origin::Local, false);
        ASSERT_TRUE(r.ok) << r.error;
    }
    std::string min_version()
    {
        return core->config_service().get("ota")->get_string("min_version");
    }
};
} // namespace

/// @brief HQ's backup and restore: out to a file, and back from it.
TEST_F(BackupStack, TakeAndRestoreThroughDeviceOps)
{
    set_min_version("1.2.3");
    const std::string out = dir.path + "/out.abk";
    auto name = core->ops().take_backup(out);
    ASSERT_TRUE(name.ok()) << name.error.str();
    struct stat st;
    ASSERT_EQ(::stat(out.c_str(), &st), 0);
    EXPECT_EQ(st.st_mode & 0777, 0600u);
    ASSERT_EQ(::stat((dir.path + "/pst/backup/" + *name).c_str(), &st), 0);
    EXPECT_EQ(st.st_mode & 0777, 0600u);
    EXPECT_EQ(fs.read(out)->find("1.2.3"), std::string::npos);

    set_min_version("9.9.9");
    Error e = core->ops().restore(out);
    ASSERT_TRUE(e.ok()) << e.str();
    EXPECT_EQ(min_version(), "1.2.3");
    EXPECT_EQ(core->config_service().get("ota")->origin_of("min_version"), Origin::Local);

    std::string bad = *fs.read(out);
    bad[bad.size() / 2] = char(bad[bad.size() / 2] ^ 1);
    fs.write(out, bad);
    set_min_version("9.9.9");
    e = core->ops().restore(out);
    EXPECT_NE(e.message.find("damaged"), std::string::npos) << e.str();
    EXPECT_EQ(min_version(), "9.9.9");
}

/// @brief Restored network settings that cut the connection are undone; the rest of the restore stays.
TEST_F(BackupStack, NetworkSettingsAreOnTrial)
{
    auto set_net = [&](const std::string& yaml) {
        auto r = core->config_service().set("networkd", yaml, Origin::Hq, true);
        ASSERT_TRUE(r.ok) << r.error;
        core->config_service().drop_pending_change();
    };
    auto network = [&] { return core->config_service().get("networkd")->to_yaml(); };
    set_min_version("1.2.3");
    const std::string before = network();
    const std::string out = dir.path + "/out.abk";
    ASSERT_TRUE(core->ops().take_backup(out).ok());
    set_min_version("9.9.9");
    set_net("dns:\n  servers: [192.0.2.53]\n");
    const std::string changed = network();
    ASSERT_NE(before, changed);

    ASSERT_TRUE(core->ops().restore(out).ok());
    EXPECT_EQ(network(), before);
    EXPECT_FALSE(core->config_service().pending_change().empty());
    EXPECT_NE(core->ops().restore(out).message.find("waiting"), std::string::npos);
    ts.mono += 700ull * 1'000'000'000; // networkd never applied it
    core->tick_changes();
    EXPECT_EQ(network(), changed);
    EXPECT_EQ(min_version(), "1.2.3");
}

/// @brief The operator's commands: create, list, verify, preview, restore.
TEST_F(BackupStack, OperatorCommands)
{
    set_min_version("1.2.3");
    auto made = core->call_spoke("backup", "create", JValue::object(), 10);
    ASSERT_TRUE(made.ok()) << made.error.str();
    set_min_version("9.9.9");
    JValue name = JValue::object();
    name.set("name", JValue((*made).get_string("name")));
    EXPECT_EQ(core->call_spoke("backup", "list", JValue::object(), 10)->items().size(), 1u);
    EXPECT_TRUE(core->call_spoke("backup", "verify", name, 10)->get_bool("verified"));
    const std::string preview = core->call_spoke("backup", "preview", name, 10)->dump();
    EXPECT_NE(preview.find("replace"), std::string::npos) << preview;
    EXPECT_EQ(min_version(), "9.9.9");
    auto r = core->call_spoke("backup", "restore", name, 10);
    ASSERT_TRUE(r.ok()) << r.error.str();
    EXPECT_EQ(min_version(), "1.2.3");
    name.set("name", JValue(std::string("../../etc/passwd")));
    for (const char* op : {"verify", "preview", "restore", "export"}) EXPECT_FALSE(core->call_spoke("backup", op, name, 10).ok()) << op;
}
