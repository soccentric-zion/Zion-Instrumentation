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
 * @file daemons/istate/test/test_defaults_merge.cpp
 * @brief the defaults of another release reach a device that has a configuration already (REQ §6, §7.9)
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include <gtest/gtest.h>

#include "instr/common/filesystem.h"
#include "instr/istate/core.h"
#include "instr/platform/simulated.h"

using namespace instr;
using namespace instr::istate;

namespace
{
using Defaults = std::map<std::string, std::string>;

/// @brief Storage that counts writes and loses its power at one of them.
struct CutFs : SimulatedFileSystem
{
    int writes = 0; ///< Writes so far.
    int cut_at = 1 << 30; ///< First write that fails; all after it fail too.
    std::vector<std::string> system; ///< Files written below /pst/system.
    Error write(const std::string& path, const std::string& data, bool append = false) override
    {
        if (writes++ >= cut_at) return Error::make(Errc::Io, "power cut", path);
        if (path.rfind("/pst/system/", 0) == 0) system.push_back(path);
        return SimulatedFileSystem::write(path, data, append);
    }
    Error remove(const std::string& path, bool recursive) override
    {
        return writes > cut_at ? Error::make(Errc::Io, "power cut", path) : SimulatedFileSystem::remove(path, recursive);
    }
};

/// @brief A device that starts one release after another on the same storage.
struct Device
{
    CutFs fs;
    platform::SimulatedPlatform plat;
    ManualTimeSource ts;
    MemorySink sink;
    Logger log{sink, ts};
    std::unique_ptr<IstateCore> core;

    IstateCore& start(const Defaults& release, const std::function<void(IstateCore&)>& before = {})
    {
        core.reset();
        fs.system.clear();
        IstateOptions o;
        o.pst_root = "/pst";
        o.run_dir = "/run/instrumentation";
        core = std::make_unique<IstateCore>(o, fs, plat, ts, log);
        core->set_default_provider([release] { return release; });
        if (before) before(*core);
        core->boot(release);
        return *core;
    }
    ConfigDocument doc(const std::string& daemon) const
    {
        return core->pst().load_config(daemon).value;
    }
    std::string yaml(const std::string& daemon) const
    {
        return doc(daemon).to_yaml();
    }
    void set(const std::string& daemon, const std::string& yaml, Origin o)
    {
        const auto r = core->config_service().set(daemon, yaml, o, false);
        ASSERT_TRUE(r.ok) << r.error;
    }
};

const Defaults kOld{{"monitord", "# as shipped\ninterval: 5\nlevel: INFO\nold: 1\nl: [a, b, c]\n"}, {"ota", "# as shipped\nenabled: true\n"}};
const Defaults kNew{{"monitord", "# as shipped\ninterval: 9\nlevel: INFO\nfresh: 2\nl: [x]\n"}, {"ota", "# as shipped\nenabled: false\n"}};
const char* const kOldYaml = "interval: 5\nl:\n  - a\n  - b\n  - c\nlevel: INFO\nold: 1\n";
const char* const kNewYaml = "fresh: 2\ninterval: 9\nl:\n  - x\nlevel: INFO\n";

std::string shipped(const std::string& daemon)
{
    NativeFileSystem real;
    return *real.read(std::string(REPO_ROOT) + "/system/defaults/" + daemon + "/config.yaml");
}
JValue schema(const std::string& daemon)
{
    NativeFileSystem real;
    return *load_schema_text(*real.read(std::string(REPO_ROOT) + "/schemas/" + daemon + ".schema.json"));
}

/// @brief How releases up to image 12 left a new device: documents as shipped, no origins, no fingerprint.
void seed_like_image_12(Device& d, const Defaults& release)
{
    BudgetManager none{d.fs, "/pst"};
    PstStore pst{d.fs, "/pst", none};
    pst.mount();
    for (const auto& kv : release) ASSERT_TRUE(pst.write_protected("system/" + kv.first + "/config.yaml", kv.second).ok());
    ASSERT_TRUE(pst.set_schema_version("1").ok());
}
} // namespace

/// @brief Untouched settings follow the release; the next start writes nothing.
TEST(DefaultsMerge, UntouchedSettingsFollowTheRelease)
{
    Device d;
    d.start(kOld);
    EXPECT_EQ(d.yaml("monitord"), kOldYaml);
    d.start(kNew);
    EXPECT_EQ(d.yaml("monitord"), kNewYaml);
    EXPECT_EQ(d.yaml("ota"), "enabled: false\n");
    EXPECT_EQ(d.core->pst().config("monitord")->to_yaml(), kNewYaml);
    std::string audit;
    for (const auto& e : d.core->audit().entries())
        if (e.action == "config_migration") audit = e.detail_json;
    for (const char* k : {"\"monitord/fresh\"", "\"monitord/interval\"", "\"monitord/l\"", "\"monitord/old\"", "\"ota/enabled\""}) EXPECT_NE(audit.find(k), std::string::npos) << k << " " << audit;
    d.start(kNew);
    EXPECT_TRUE(d.fs.system.empty()) << d.fs.system.front();
}

/// @brief Whatever an operator, HQ or an application set stays, dropped keys included.
TEST(DefaultsMerge, SetValuesStay)
{
    for (const Origin who : {Origin::Local, Origin::Hq, Origin::App})
    {
        Device d;
        d.start(kOld);
        d.set("monitord", "interval: 7\nold: 3\nl: [q]\n", who);
        d.start(kNew);
        EXPECT_EQ(d.yaml("monitord"), "fresh: 2\ninterval: 7\nl:\n  - q\nlevel: INFO\nold: 3\n");
        for (const char* k : {"interval", "old", "l.0"}) EXPECT_EQ(d.doc("monitord").origin_of(k), who);
        EXPECT_EQ(d.doc("monitord").origin_of("fresh"), Origin::Default);
        d.start(kNew);
        EXPECT_TRUE(d.fs.system.empty());
    }
}

/// @brief A value set to what was the default anyway is still somebody's choice.
TEST(DefaultsMerge, AValueSetToTheDefaultStays)
{
    Device d;
    d.start(kOld);
    d.set("monitord", "interval: 5\n", Origin::Local);
    d.start(kNew);
    EXPECT_EQ(d.doc("monitord").get_int("interval"), 5);
}

/// @brief Back in the other slot the old release finds its own defaults and no unknown key.
TEST(DefaultsMerge, RollbackPutsTheOldDefaultsBack)
{
    Device d;
    d.start(kOld);
    d.set("ota", "enabled: true\n", Origin::Local);
    d.start(kNew);
    d.set("monitord", "level: DEBUG\n", Origin::Hq);
    d.start(kOld);
    EXPECT_EQ(d.yaml("monitord"), "interval: 5\nl:\n  - a\n  - b\n  - c\nlevel: DEBUG\nold: 1\n");
    EXPECT_EQ(d.yaml("ota"), "enabled: true\n");
    d.start(kNew);
    EXPECT_EQ(d.doc("monitord").get_int("interval"), 9);
}

/// @brief Power is cut at every write of the first start: the next one completes the merge.
TEST(DefaultsMerge, PowerCutAtEveryWrite)
{
    int in_merge = 0;
    for (int cut = 0;; ++cut)
    {
        ASSERT_LT(cut, 500);
        Device d;
        d.start(kOld);
        d.set("monitord", "level: DEBUG\n", Origin::Local);
        d.fs.cut_at = d.fs.writes + cut;
        d.start(kNew);
        const bool finished = d.fs.writes <= d.fs.cut_at;
        d.fs.cut_at = 1 << 30;
        // What the disk holds now is a complete old or new document.
        d.start(kNew);
        EXPECT_EQ(d.yaml("monitord"), "fresh: 2\ninterval: 9\nl:\n  - x\nlevel: DEBUG\n") << cut;
        EXPECT_EQ(d.doc("monitord").origins_to_yaml(), "fresh: default\ninterval: default\nl.0: default\nl.__count: default\nlevel: local\n") << cut;
        EXPECT_EQ(d.yaml("ota"), "enabled: false\n") << cut;
        EXPECT_FALSE(d.fs.exists("/pst/system/.restore"));
        if (!d.fs.system.empty()) ++in_merge;
        d.start(kNew);
        EXPECT_TRUE(d.fs.system.empty()) << cut;
        if (finished) break;
    }
    EXPECT_GT(in_merge, 15);
}

/// @brief Power is cut while a setting is stored: it never passes for a default afterwards.
TEST(DefaultsMerge, PowerCutWhileSettingNeverLooksLikeADefault)
{
    for (int cut = 0;; ++cut)
    {
        ASSERT_LT(cut, 100);
        Device d;
        d.start(kOld);
        d.fs.cut_at = d.fs.writes + cut;
        const bool stored = d.core->config_service().set("monitord", "interval: 7\nl: [q, r, s, t]\n", Origin::Local, false).ok;
        d.fs.cut_at = 1 << 30;
        d.start(kOld);
        const bool edited = d.doc("monitord").get_int("interval") == 7;
        d.start(kNew);
        if (edited) { EXPECT_EQ(d.yaml("monitord"), "fresh: 2\ninterval: 7\nl:\n  - q\n  - r\n  - s\n  - t\nlevel: INFO\n") << cut; }
        if (stored)
        {
            EXPECT_TRUE(edited);
            break;
        }
    }
}

/// @brief Without readable origins nothing is replaced or dropped; missing keys are still added.
TEST(DefaultsMerge, LostOriginsOnlyAdd)
{
    for (const bool gone : {true, false})
    {
        Device d;
        d.start(kOld);
        d.set("monitord", "interval: 7\n", Origin::Local);
        for (const char* f : {"", ".bak"})
        {
            const std::string side = std::string("/pst/system/monitord/origins.yaml") + f;
            if (gone)
            {
                d.fs.remove(side, false);
                d.fs.remove(side + ".checksum", false);
            }
            else d.fs.write(side, "interval: default\nl.0: default\n");
        }
        d.start(kNew);
        const std::string want = "fresh: 2\ninterval: 7\nl:\n  - a\n  - b\n  - c\nlevel: INFO\nold: 1\n";
        EXPECT_EQ(d.yaml("monitord"), want);
        // Storing the document does not turn unknown into default.
        Defaults next = kNew;
        next["monitord"] = "interval: 11\nlevel: WARN\nl: []\nfresh: 3\n";
        d.start(next);
        EXPECT_EQ(d.yaml("monitord"), "fresh: 3\ninterval: 7\nl:\n  - a\n  - b\n  - c\nlevel: INFO\nold: 1\n");
        d.start(next);
        EXPECT_TRUE(d.fs.system.empty());
    }
}

/// @brief Image 12 to this one, with the documents and schemas they ship: the log source changes, an edit stays.
TEST(DefaultsMerge, FirstStartAfterImage12)
{
    std::string old = shipped("logmanager");
    const std::string added = "    path: system\n    level: WARNING\n";
    ASSERT_NE(old.find(added), std::string::npos);
    old.replace(old.find(added), added.size(), "    level: INFO\n");
    const Defaults before{{"logmanager", old}, {"monitord", shipped("monitord")}};
    const Defaults now{{"logmanager", shipped("logmanager")}, {"monitord", shipped("monitord")}};
    const auto schemas = [](IstateCore& c) {
        for (const char* n : {"logmanager", "monitord"}) c.config_service().set_schema(n, schema(n));
        c.config_backup().set_schemas([](const std::string& n) { return Result<JValue>::good(schema(n)); });
    };
    for (const bool edited : {false, true})
    {
        Device d;
        seed_like_image_12(d, before);
        if (edited)
        {
            // Stored by image 12: document and origins of every key.
            auto doc = ConfigDocument::parse(old, JValue::object(), "old").value;
            doc.set("budget_bytes", "1048576", Origin::Local);
            ASSERT_TRUE(d.fs.exists("/pst/system/logmanager/config.yaml"));
            BudgetManager none{d.fs, "/pst"};
            ASSERT_TRUE(PstStore(d.fs, "/pst", none).save_config("logmanager", doc).ok());
        }
        d.start(now, schemas);
        const auto doc = d.doc("logmanager");
        EXPECT_EQ(doc.get_string("sources.0.path"), "system");
        EXPECT_EQ(doc.get_string("sources.0.level"), "WARNING");
        EXPECT_EQ(doc.get_int("budget_bytes"), edited ? 1048576 : 134217728);
        d.start(now, schemas);
        EXPECT_TRUE(d.fs.system.empty());
    }
}

/// @brief Every shipped file has the comment by which an untouched document of image 12 is known.
TEST(DefaultsMerge, ShippedFilesAreRecognised)
{
    for (const char* d : {"alarms", "backup", "faults", "hardware", "istate", "logmanager", "monitord", "networkd", "ota", "telemetry"})
    {
        const std::string text = shipped(d);
        const auto untouched = read_document(text, nullptr, d).value;
        const auto edited = read_document(untouched.to_yaml(), nullptr, d).value;
        EXPECT_NE(untouched.origins_to_yaml(), "{}\n") << d;
        EXPECT_EQ(edited.origins_to_yaml(), "{}\n") << d;
    }
    EXPECT_EQ(read_document("# mine\nb: 1\na: 2\n", nullptr, "x").value.origins_to_yaml(), "{}\n");
}

/// @brief Defaults that do not fit what is set here: the old document stays, it is logged, the others are merged.
TEST(DefaultsMerge, AResultThatDoesNotValidateIsNotStored)
{
    Defaults release = kNew;
    Device d;
    d.start(kOld);
    d.set("monitord", "old: 3\n", Origin::Local);
    const std::string before = d.yaml("monitord");
    const auto strict = [](IstateCore& c) {
        c.config_service().set_validator("monitord", [](const JValue& doc) { return doc.find("old") ? std::vector<std::string>{"[old] unknown"} : std::vector<std::string>{}; });
    };
    d.start(release, strict);
    EXPECT_EQ(d.yaml("monitord"), before);
    EXPECT_EQ(d.yaml("ota"), "enabled: false\n");
    bool logged = false;
    for (const auto& r : d.sink.records()) logged |= r.level == LogLevel::Error && r.message.find("monitord") != std::string::npos;
    EXPECT_TRUE(logged);
    // Not recorded as merged: once it fits, it is done.
    d.start(release);
    EXPECT_EQ(d.doc("monitord").get_int("interval"), 9);
}

/// @brief A damaged document is not replaced by defaults without a word.
TEST(DefaultsMerge, ADamagedDocumentIsLeftAlone)
{
    Device d;
    d.start(kOld);
    for (const char* f : {"", ".bak"}) d.fs.write(std::string("/pst/system/monitord/config.yaml") + f, "torn");
    d.start(kNew);
    EXPECT_FALSE(d.core->pst().load_config("monitord").ok());
    EXPECT_EQ(d.yaml("ota"), "enabled: false\n");
}

/// @brief A network change that was still waiting is undone first, then the defaults are merged.
TEST(DefaultsMerge, AWaitingNetworkChangeIsUndoneFirst)
{
    const Defaults one{{"networkd", "# n\nhostname: a\ntimezone: UTC\ninterfaces:\n  - {name: end0, type: ethernet}\n"}};
    const Defaults two{{"networkd", "# n\nhostname: b\ntimezone: UTC\ninterfaces:\n  - {name: end0, type: ethernet, metric: 100}\n"}};
    Device d;
    d.start(one);
    const auto r = d.core->config_service().set("networkd", "timezone: Europe/Berlin\ninterfaces: [{name: end0, type: ethernet, ipv4: {method: static, addresses: [10.0.0.5/24]}}]\n", Origin::Local, false);
    ASSERT_TRUE(r.ok) << r.error;
    ASSERT_FALSE(r.change_id.empty());
    d.start(two);
    EXPECT_EQ(d.yaml("networkd"), "hostname: b\ninterfaces:\n  - metric: 100\n    name: end0\n    type: ethernet\ntimezone: UTC\n");
    EXPECT_TRUE(d.core->config_service().pending_change().empty());
}

/// @brief An archive of another release gets this one's defaults; what was set in it stays.
TEST(DefaultsMerge, RestoreOfAnotherReleasesArchive)
{
    Device d;
    d.start(kOld);
    d.set("monitord", "level: DEBUG\n", Origin::Local);
    const auto archive = d.core->config_backup().snapshot().value;
    const auto strict = [](IstateCore& c) {
        c.config_backup().set_schemas([](const std::string& n) {
            return load_schema_text(n == "monitord" ? R"({"type":"object","additionalProperties":false,"properties":{"interval":{},"level":{},"fresh":{},"l":{}}})" : "{}");
        });
    };
    d.start(kNew, strict);
    d.set("monitord", "interval: 30\n", Origin::Hq);
    const Error e = d.core->restore_config(archive, "1", "test");
    ASSERT_TRUE(e.ok()) << e.str();
    EXPECT_EQ(d.yaml("monitord"), "fresh: 2\ninterval: 9\nl:\n  - x\nlevel: DEBUG\n");
    EXPECT_EQ(d.yaml("ota"), "enabled: false\n");
    d.start(kNew, strict);
    EXPECT_TRUE(d.fs.system.empty());
}

/// @brief After a system reset the release's defaults are there and recorded as merged.
TEST(DefaultsMerge, AfterASystemResetNothingIsLeftToMerge)
{
    Device d;
    d.start(kOld);
    d.set("monitord", "interval: 7\n", Origin::Local);
    d.core.reset();
    d.fs.remove("/pst/system", true); // instr-factory-reset; test_system_files.cpp runs the script itself
    d.start(kNew);
    EXPECT_EQ(d.yaml("monitord"), kNewYaml);
    d.start(kNew);
    EXPECT_TRUE(d.fs.system.empty());
}
