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
 * @file daemons/backup/test/test_domain.cpp
 * @brief backup domain (REQ §12). Roundtrip, exclusions, encryption,
 *
 * preview, transactional restore, replacement-board semantics.
 *
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include <gtest/gtest.h>

#include "instr/backup/daemon.h"
#include "instr/common/filesystem.h"
#include "instr/common/tar.h"

using namespace instr;
using namespace instr::backup;
using namespace instr::backup::domain;

namespace
{
Snapshot sample()
{
    Snapshot s;
    s.files["istate/config.yaml"] = "enabled: true\n";
    s.files["networkd/config.yaml"] = "wifi: {psk: SUPER-SECRET}\n";
    s.files["networkd/origins.yaml"] = "wifi.psk: local\n";
    s.key = std::string(32, 'k');
    s.device_serial = "SIM-1";
    s.hardware_revision = "rev-a";
    s.schema_version = "2";
    s.firmware_version = "1.0.0";
    return s;
}
/// @brief An archive with any contents, for testing what open() refuses.
std::string forge(const Snapshot& s, const std::string& manifest, const FileSet& files)
{
    std::vector<tar::FileEntry> e(1);
    e[0].name = "__manifest__.json";
    e[0].data = manifest;
    for (const auto& kv : files)
    {
        e.emplace_back();
        e.back().name = kv.first;
        e.back().data = kv.second;
    }
    return crypto::aead_seal(s.key, tar::write_ustar(e), [](uint8_t* out, size_t n) { (void)crypto::random_bytes(out, n); });
}
std::string manifest_for(const FileSet& files)
{
    std::string sums;
    for (const auto& kv : files) sums += (sums.empty() ? "" : ",") + ("\"" + kv.first + "\":\"" + crypto::sha256(kv.second).hex() + "\"");
    return "{\"hardware_revision\":\"rev-a\",\"schema_version\":\"2\",\"sha256\":{" + sums + "}}";
}
} // namespace

/// @brief An archive gives back exactly what went in, and shows none of it.
TEST(BackupArchive, RoundTripAndOpaque)
{
    const Snapshot s = sample();
    auto blob = BackupEngine::seal(s, 1700000000);
    ASSERT_TRUE(blob.ok()) << blob.error.str();
    EXPECT_EQ(blob->find("SUPER-SECRET"), std::string::npos);
    EXPECT_EQ(blob->find("networkd"), std::string::npos);
    auto a = BackupEngine::open(*blob, s);
    ASSERT_TRUE(a.ok()) << a.error.str();
    EXPECT_EQ(a->files, s.files);
    EXPECT_EQ(a->manifest.created_unix_s, 1700000000);
    EXPECT_EQ(a->manifest.device_serial, "SIM-1");
}

/// @brief No key, no archive: never one in the clear.
TEST(BackupArchive, NoKeyNoArchive)
{
    Snapshot s = sample();
    s.key.clear();
    EXPECT_FALSE(BackupEngine::seal(s, 1).ok());
    s = sample();
    s.files.clear();
    EXPECT_FALSE(BackupEngine::seal(s, 1).ok());
}

/// @brief One changed byte anywhere, another device's key, or a cut-off file: refused.
TEST(BackupArchive, DamageIsDetected)
{
    const Snapshot s = sample();
    const std::string blob = *BackupEngine::seal(s, 1);
    for (size_t at = 0; at < blob.size(); at += 97)
    {
        std::string bad = blob;
        bad[at] = char(bad[at] ^ 1);
        EXPECT_FALSE(BackupEngine::open(bad, s).ok()) << at;
    }
    EXPECT_FALSE(BackupEngine::open(blob.substr(0, blob.size() / 2), s).ok());
    EXPECT_FALSE(BackupEngine::open("", s).ok());
    Snapshot other = s;
    other.key = std::string(32, 'x');
    EXPECT_NE(BackupEngine::open(blob, other).error.message.find("another device"), std::string::npos);
}

/// @brief Files and manifest must agree completely.
TEST(BackupArchive, ManifestMustMatch)
{
    const Snapshot s = sample();
    const FileSet f{{"istate/config.yaml", "a: 1\n"}};
    EXPECT_TRUE(BackupEngine::open(forge(s, manifest_for(f), f), s).ok());
    EXPECT_FALSE(BackupEngine::open(forge(s, "", f), s).ok());
    EXPECT_FALSE(BackupEngine::open(forge(s, manifest_for(f), {{"istate/config.yaml", "a: 2\n"}}), s).ok());
    EXPECT_FALSE(BackupEngine::open(forge(s, manifest_for(f), {{"istate/config.yaml", "a: 1\n"}, {"extra", "x"}}), s).ok());
    EXPECT_FALSE(BackupEngine::open(forge(s, manifest_for(f), {}), s).ok());
}

/// @brief Other hardware and a newer schema are refused; an older schema is not.
TEST(BackupArchive, Compatibility)
{
    const Snapshot s = sample();
    const std::string blob = *BackupEngine::seal(s, 1);
    Snapshot here = s;
    here.hardware_revision = "rev-b";
    EXPECT_EQ(BackupEngine::open(blob, here).error.code, Errc::NotSupported);
    here = s;
    here.schema_version = "1";
    EXPECT_EQ(BackupEngine::open(blob, here).error.code, Errc::VersionMismatch);
    here.schema_version = "3";
    EXPECT_TRUE(BackupEngine::open(blob, here).ok());
}

/// @brief The preview names every file on either side.
TEST(BackupArchive, Preview)
{
    const Snapshot s = sample();
    auto a = BackupEngine::open(*BackupEngine::seal(s, 1), s);
    std::string got;
    for (const auto& e : BackupEngine::preview(*a, {{"istate/config.yaml", "enabled: true\n"}, {"networkd/config.yaml", "x"}, {"ota/config.yaml", "y"}})) got += e.path + "=" + e.action + " ";
    EXPECT_EQ(got, "istate/config.yaml=unchanged networkd/config.yaml=replace networkd/origins.yaml=add ota/config.yaml=keep ");
}

/// @brief Only names the engine gives out are ever used as a path.
TEST(BackupStore, NamesAreValidated)
{
    for (const char* good : {"backup-1700000000.abk", "backup-0-12.abk"}) EXPECT_TRUE(BackupEngine::valid_name(good)) << good;
    for (const char* bad : {"", "backup-.abk", "backup-1.abk/../x", "../backup-1.abk", "backup-1.tar", "backup-1-.abk", "backup-1.abk.tmp-3", "/etc/passwd", "backup-1-2-3.abk"}) EXPECT_FALSE(BackupEngine::valid_name(bad)) << bad;
    SimulatedFileSystem fs;
    fs.write("/secret", "x");
    BackupEngine e(fs, "/pst/backup");
    EXPECT_EQ(e.read("../../secret").error.code, Errc::InvalidArgument);
}

/// @brief Two backups in one second are two archives; old ones go by count and by space.
TEST(BackupStore, RetentionByCountAndSpace)
{
    SimulatedFileSystem fs;
    BackupEngine e(fs, "/pst/backup");
    Snapshot s = sample();
    EXPECT_EQ(e.create(s, 100, 3)->name, "backup-100.abk");
    EXPECT_EQ(e.create(s, 100, 3)->name, "backup-100-1.abk");
    ASSERT_TRUE(e.create(s, 200, 3).ok());
    ASSERT_TRUE(e.create(s, 300, 3).ok());
    auto l = e.list();
    ASSERT_EQ(l.size(), 3u);
    EXPECT_EQ(l[0].name, "backup-300.abk");
    EXPECT_EQ(l[2].name, "backup-100-1.abk");
    s.budget_bytes = l[0].size_bytes * 2 + 10;
    ASSERT_TRUE(e.create(s, 400, 3).ok());
    l = e.list();
    ASSERT_EQ(l.size(), 2u);
    EXPECT_EQ(l[1].name, "backup-300.abk");
    s.budget_bytes = 1; // the newest stays all the same
    ASSERT_TRUE(e.create(s, 500, 3).ok());
    l = e.list();
    ASSERT_EQ(l.size(), 1u);
    EXPECT_EQ(l[0].name, "backup-500.abk");
}

/// @brief A full disk leaves the older archives alone and no half archive behind.
TEST(BackupStore, FailedWriteLeavesNothing)
{
    SimulatedFileSystem fs;
    BackupEngine e(fs, "/pst/backup");
    ASSERT_TRUE(e.create(sample(), 100, 1).ok());
    fs.fail_renames(true);
    EXPECT_FALSE(e.create(sample(), 200, 1).ok());
    fs.reset_injections();
    ASSERT_EQ(e.list().size(), 1u);
    EXPECT_EQ(e.list()[0].name, "backup-100.abk");
    EXPECT_EQ(fs.list_dir("/pst/backup")->size(), 1u);
}

/// @brief A backup is due by the age of the newest archive, so also after a restart.
TEST(BackupSchedule, DueByAge)
{
    SimulatedFileSystem fs;
    ManualTimeSource ts;
    std::vector<std::string> events;
    auto start = [&] {
        auto c = std::make_unique<BackupCore>(fs, "/pst/backup", ts);
        c->set_istate([] { return Result<Snapshot>::good(sample()); }, nullptr);
        c->set_event_sink([&](const std::string& action, const std::string& archive, bool ok, const std::string&) { events.push_back(action + (ok ? " " : " failed ") + archive); });
        EXPECT_TRUE(c->set_schedule(true, 3600).ok());
        return c;
    };
    auto core = start();
    core->run_schedule();
    core->run_schedule();
    EXPECT_EQ(core->engine().list().size(), 1u);
    ts.wall += 1800ll * 1'000'000'000;
    core = start();
    core->run_schedule();
    EXPECT_EQ(events.size(), 1u);
    ts.wall += 1800ll * 1'000'000'000;
    core->run_schedule();
    EXPECT_EQ(events, (std::vector<std::string>{"scheduled backup-1700000000.abk", "scheduled backup-1700003600.abk"}));
    ts.wall = 1'000'000'000; // no clock yet after power-up
    core->run_schedule();
    EXPECT_EQ(events.size(), 2u);
    EXPECT_FALSE(core->set_schedule(true, 1).ok());
}

/// @brief Nothing reaches istate unless the archive passed every check.
TEST(BackupRestore, OnlyCheckedArchivesAreCommitted)
{
    SimulatedFileSystem fs;
    ManualTimeSource ts;
    BackupCore core(fs, "/pst/backup", ts);
    int commits = 0;
    core.set_istate([] { return Result<Snapshot>::good(sample()); },
                    [&](const OpenArchive& a) {
                        ++commits;
                        EXPECT_EQ(a.files, sample().files);
                        return Error::none();
                    });
    const std::string blob = *BackupEngine::seal(sample(), 1);
    std::string bad = blob;
    bad.back() = char(bad.back() ^ 1);
    EXPECT_FALSE(core.restore(bad, "x").ok());
    EXPECT_EQ(commits, 0);
    auto r = core.restore(blob, "x");
    ASSERT_TRUE(r.ok());
    EXPECT_EQ(*r, 3u);
    EXPECT_EQ(commits, 1);
}

// §7.10: "HQ uploads encrypted to HQ's public key". The local archive key is
// derived from device identity, which protects an archive sitting on the
// device — it does nothing for one in transit or at rest at HQ, and anything
// holding the device secret could read it. These pin the separate path.
/// @brief An HQ-destined archive is sealed to HQ's key and opaque to the local key.
TEST(BackupEncryption, ArchiveForHqIsSealedToHqKeyAndOpaqueLocally)
{
    auto rng = [](uint8_t* out, size_t n) { (void)crypto::random_bytes(out, n); };
    crypto::X25519Key hq = crypto::x25519_generate(rng);

    SimulatedFileSystem fs;
    BackupOptions opts;
    opts.hq_public_key = std::string(reinterpret_cast<const char*>(hq.pub.data()), 32);
    BackupEngine eng(fs, "/pst/backup", opts);
    ASSERT_TRUE(eng.hq_upload_available());

    const std::string payload = "network:\n  ssid: site-wifi\n  psk: SUPER-SECRET\n";
    auto sealed = eng.seal_for_hq(payload);
    ASSERT_TRUE(sealed.ok()) << sealed.error.str();

    // The plaintext must not survive anywhere in the sealed blob.
    EXPECT_EQ(sealed->find("SUPER-SECRET"), std::string::npos);
    EXPECT_EQ(sealed->find("site-wifi"), std::string::npos);

    // HQ opens it with its private key.
    auto opened = BackupEngine::open_from_hq(*sealed, std::string(reinterpret_cast<const char*>(hq.priv.data()), 32));
    ASSERT_TRUE(opened.ok()) << opened.error.str();
    EXPECT_EQ(*opened, payload);

    // A different HQ key cannot: the seal is to one recipient, not to anyone
    // who happens to hold the device.
    crypto::X25519Key other = crypto::x25519_generate(rng);
    auto wrong = BackupEngine::open_from_hq(*sealed, std::string(reinterpret_cast<const char*>(other.priv.data()), 32));
    EXPECT_FALSE(wrong.ok());
}

/// @brief Every seal uses a fresh ephemeral X25519 keypair.
TEST(BackupEncryption, EachSealUsesAFreshEphemeralKey)
{
    auto rng = [](uint8_t* out, size_t n) { (void)crypto::random_bytes(out, n); };
    crypto::X25519Key hq = crypto::x25519_generate(rng);
    SimulatedFileSystem fs;
    BackupOptions opts;
    opts.hq_public_key = std::string(reinterpret_cast<const char*>(hq.pub.data()), 32);
    BackupEngine eng(fs, "/pst/backup", opts);
    auto a = eng.seal_for_hq("same plaintext");
    auto b = eng.seal_for_hq("same plaintext");
    ASSERT_TRUE(a.ok());
    ASSERT_TRUE(b.ok());
    EXPECT_NE(*a, *b) << "identical ciphertext for identical input leaks equality";
}

/// @brief Without an HQ key the upload is refused, never sent in the clear.
TEST(BackupEncryption, WithoutAnHqKeyUploadIsRefusedNotSentInTheClear)
{
    SimulatedFileSystem fs;
    BackupOptions opts;
    BackupEngine eng(fs, "/pst/backup", opts);
    EXPECT_FALSE(eng.hq_upload_available());
    auto sealed = eng.seal_for_hq("config");
    EXPECT_FALSE(sealed.ok());
    EXPECT_NE(sealed.error.message.find("refusing"), std::string::npos);
}
