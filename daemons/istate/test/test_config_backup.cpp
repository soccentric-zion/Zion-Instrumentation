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
 * @file daemons/istate/test/test_config_backup.cpp
 * @brief istate side of backup and restore: what is in it, and all or nothing at every interruption point (REQ §7.10, §12)
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include <gtest/gtest.h>

#include "instr/common/config_sink.h"
#include "instr/common/crypto.h"
#include "instr/istate/config_backup.h"

using namespace instr;
using namespace instr::istate;

namespace
{
/// @brief A store whose disk can fail one write, or every write from some point on.
struct FlakyFs : SimulatedFileSystem
{
    int writes = 0;            ///< Writes so far.
    int fail_from = 1 << 30;   ///< First write that fails.
    int fail_count = 1 << 30;  ///< How many fail.
    Error write(const std::string& path, const std::string& data, bool append = false) override
    {
        const int n = writes++;
        if (n >= fail_from && n - fail_from < fail_count) return Error::make(Errc::Io, "disk", path);
        return SimulatedFileSystem::write(path, data, append);
    }
};

struct Store
{
    FlakyFs& fs;
    BudgetManager budgets{fs, "/pst"};
    PstStore pst{fs, "/pst", budgets};
    ConfigBackup backup{pst, fs};
    explicit Store(FlakyFs& f) : fs(f)
    {
    }
};

const ConfigBackup::Files kOld{{"istate/config.yaml", "enabled: true\n"}, {"ota/config.yaml", "enabled: true\n"}, {"ota/origins.yaml", "enabled: local\n"}};
const ConfigBackup::Files kNew{{"istate/config.yaml", "enabled: false\n"}, {"ota/config.yaml", "enabled: false\n"}, {"backup/config.yaml", "enabled: false\n"}, {"backup/origins.yaml", "enabled: hq\n"}};

void fill(Store& s)
{
    ASSERT_TRUE(s.pst.set_schema_version("1").ok());
    for (const auto& kv : kOld) ASSERT_TRUE(s.pst.write_protected("system/" + kv.first, kv.second).ok());
}
} // namespace

/// @brief A restore replaces, adds and removes; a daemon it does not mention stays.
TEST(ConfigBackup, CommitReplacesTheConfiguration)
{
    FlakyFs fs;
    Store s(fs);
    fill(s);
    ASSERT_TRUE(s.pst.write_protected("system/faults/config.yaml", "enabled: true\n").ok());
    Error e = s.backup.commit(kNew, "1");
    ASSERT_TRUE(e.ok()) << e.str();
    auto want = kNew;
    want["faults/config.yaml"] = "enabled: true\n";
    EXPECT_EQ(*s.backup.snapshot(), want); // ota/origins.yaml is gone
    EXPECT_FALSE(fs.exists("/pst/system/.restore"));
}

/// @brief Power is cut at every single write: after the next start it is all old or all new.
TEST(ConfigBackup, PowerCutAtEveryWrite)
{
    int old_seen = 0, new_seen = 0;
    for (int cut = 0;; ++cut)
    {
        FlakyFs fs;
        {
            Store s(fs);
            fill(s);
            fs.fail_from = fs.writes + cut;
            if (s.backup.commit(kNew, "1").ok())
            {
                EXPECT_GT(new_seen, 5);
                break;
            }
        }
        fs.fail_from = 1 << 30;
        Store s(fs); // the next start
        ASSERT_TRUE(s.backup.finish_pending().ok());
        auto now = s.backup.snapshot();
        ASSERT_TRUE(now.ok()) << now.error.str();
        EXPECT_TRUE(*now == kOld || *now == kNew) << "cut at write " << cut;
        *now == kOld ? ++old_seen : ++new_seen;
        EXPECT_FALSE(fs.exists("/pst/system/.restore"));
        ASSERT_LT(cut, 200);
    }
    EXPECT_GT(old_seen, 0);
}

/// @brief One write fails while running on: the old configuration is back at once.
TEST(ConfigBackup, FailureWhileRunningGoesBack)
{
    for (int at = 0; at < 10; ++at)
    {
        FlakyFs fs;
        Store s(fs);
        fill(s);
        fs.fail_from = fs.writes + at;
        fs.fail_count = 1;
        EXPECT_FALSE(s.backup.commit(kNew, "1").ok());
        EXPECT_EQ(*s.backup.snapshot(), kOld) << at;
        EXPECT_FALSE(fs.exists("/pst/system/.restore"));
    }
}

/// @brief Anything unexpected is refused before a single write.
TEST(ConfigBackup, InvalidContentsChangeNothing)
{
    FlakyFs fs;
    Store s(fs);
    fill(s);
    NativeFileSystem real;
    s.backup.set_schemas([&](const std::string& d) { return load_schema_text(*real.read(std::string(REPO_ROOT) + "/schemas/" + d + ".schema.json")); });
    const int before = fs.writes;
    const std::vector<ConfigBackup::Files> bad = {
        {},
        {{"../../etc/passwd", "x"}},
        {{"istate/hq-link.yaml", "x"}},
        {{"unknown/config.yaml", "enabled: true\n"}},
        {{"ota/config.yaml", "enabled: maybe\n"}},
        {{"ota/config.yaml", "enabled: true\nno_such_key: 1\n"}},
        {{"ota/config.yaml", ": : ["}},
        {{"ota/origins.yaml", "enabled: local\n"}},
        {{"ota/config.yaml", "enabled: true\n"}, {"ota/origins.yaml", "enabled: nobody\n"}},
        {{"istate/config.yaml", "enabled: true\n"}, {"ota/config.yaml", "enabled: 7\n"}},
    };
    for (size_t i = 0; i < bad.size(); ++i) EXPECT_FALSE(s.backup.commit(bad[i], "1").ok()) << i;
    EXPECT_EQ(fs.writes, before);
    EXPECT_TRUE(s.backup.commit({{"ota/config.yaml", "enabled: true\n"}}, "1").ok());
}

/// @brief The key is made once, kept, and never silently replaced.
TEST(ConfigBackup, KeyIsStable)
{
    FlakyFs fs;
    Store s(fs);
    auto k = s.backup.archive_key();
    ASSERT_TRUE(k.ok());
    EXPECT_EQ(k->size(), 32u);
    EXPECT_EQ(*Store(fs).backup.archive_key(), *k);
    fs.write("/pst/factory/backup.key", "garbage");
    EXPECT_EQ(*s.backup.archive_key(), *k); // from the second copy
    fs.write("/pst/factory/backup.key.bak", "garbage");
    EXPECT_FALSE(s.backup.archive_key().ok());
}

/// @brief An unreadable configuration fails the backup instead of being left out.
TEST(ConfigBackup, DamagedConfigurationIsReported)
{
    FlakyFs fs;
    Store s(fs);
    fill(s);
    fs.write("/pst/system/ota/config.yaml", "x");
    fs.write("/pst/system/ota/config.yaml.bak", "x");
    EXPECT_FALSE(s.backup.snapshot().ok());
}
