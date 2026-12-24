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
 * @file daemons/backup/src/domain.cpp
 * @brief backup domain logic: encrypted configuration archives, full validation before a restore, retention (REQ §7.10)
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include "instr/backup/domain.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>

#include "instr/common/atomic_file.h"
#include "instr/common/json.h"
#include "instr/common/tar.h"

namespace instr
{
/// @brief Backup daemon: encrypted archives, restore and reset (§7.10).
namespace backup
{
/// @brief Pure domain logic for this daemon: no transport, no sockets, fully unit-testable.
namespace domain
{

namespace
{
constexpr char kManifest[] = "__manifest__.json";
constexpr size_t kSealOverhead = 256; // more than nonce and tag

/// @brief Serialise a manifest to JSON.
std::string manifest_json(const BackupManifest& m)
{
    JValue j = JValue::object();
    j.set("device_serial", JValue(m.device_serial));
    j.set("hardware_revision", JValue(m.hardware_revision));
    j.set("schema_version", JValue(m.schema_version));
    j.set("firmware_version", JValue(m.firmware_version));
    j.set("created_unix_s", JValue(double(m.created_unix_s)));
    JValue sums = JValue::object();
    for (const auto& kv : m.sha256) sums.set(kv.first, JValue(kv.second));
    j.set("sha256", sums);
    return j.dump();
}

/// @brief Creation time and collision number in a valid archive name.
std::pair<int64_t, int> stamp_of(const std::string& name)
{
    char* end = nullptr;
    const int64_t t = std::strtoll(name.c_str() + 7, &end, 10);
    return {t, *end == '-' ? std::atoi(end + 1) : 0};
}
} // namespace

bool BackupEngine::valid_name(const std::string& name)
{
    // backup-<seconds>[-<n>].abk
    if (name.size() < 12 || name.size() > 48 || name.rfind("backup-", 0) != 0 || name.substr(name.size() - 4) != ".abk") return false;
    const std::string mid = name.substr(7, name.size() - 11);
    const size_t dash = mid.find('-');
    auto digits = [](const std::string& s) { return !s.empty() && s.size() < 19 && s.find_first_not_of("0123456789") == std::string::npos; };
    return dash == std::string::npos ? digits(mid) : digits(mid.substr(0, dash)) && digits(mid.substr(dash + 1));
}

Result<std::string> BackupEngine::seal(const Snapshot& snap, int64_t now_unix_s)
{
    using R = Result<std::string>;
    // Configurations hold secrets such as Wi-Fi passphrases: encrypted, or not at all.
    if (snap.key.size() != 32) return R::fail(Errc::Unavailable, "no archive key: refusing to write an unencrypted backup", "backup");
    if (snap.files.empty()) return R::fail(Errc::NotFound, "there is no configuration to back up", "backup");
    BackupManifest m;
    m.device_serial = snap.device_serial;
    m.hardware_revision = snap.hardware_revision;
    m.schema_version = snap.schema_version;
    m.firmware_version = snap.firmware_version;
    m.created_unix_s = now_unix_s;
    std::vector<tar::FileEntry> entries(1);
    for (const auto& kv : snap.files)
    {
        m.sha256[kv.first] = crypto::sha256(kv.second).hex();
        tar::FileEntry e;
        e.name = kv.first;
        e.data = kv.second;
        e.mode = 0600;
        e.mtime = uint64_t(now_unix_s);
        entries.push_back(std::move(e));
    }
    entries[0].name = kManifest;
    entries[0].data = manifest_json(m);
    entries[0].mtime = uint64_t(now_unix_s);
    const std::string plain = tar::write_ustar(entries);
    if (plain.empty()) return R::fail(Errc::InvalidArgument, "a file name is too long for the archive", "backup");
    if (plain.size() + kSealOverhead > kMaxArchive) return R::fail(Errc::BudgetExceeded, "the configuration is too large to back up", "backup");
    Error rng;
    std::string blob = crypto::aead_seal(snap.key, plain, [&](uint8_t* out, size_t n) {
        Error e = crypto::random_bytes(out, n);
        if (!e.ok()) rng = e;
    });
    return rng.ok() ? R::good(std::move(blob)) : R::fail(rng);
}

Result<OpenArchive> BackupEngine::open(const std::string& blob, const Snapshot& snap)
{
    using R = Result<OpenArchive>;
    if (blob.size() > kMaxArchive) return R::fail(Errc::BudgetExceeded, "the archive is too large", "restore");
    if (snap.key.size() != 32) return R::fail(Errc::Unavailable, "no archive key", "restore");
    auto plain = crypto::aead_open(snap.key, blob);
    if (!plain.ok()) return R::fail(Errc::Corrupt, "the archive is damaged, or was made by another device", "restore");
    auto entries = tar::read_ustar(*plain);
    if (!entries.ok()) return R::fail(entries.error);

    OpenArchive a;
    std::string manifest;
    for (auto& e : *entries)
    {
        const bool fresh = e.name == kManifest ? manifest.empty() : !a.files.count(e.name);
        if (!fresh) return R::fail(Errc::Corrupt, "the archive holds " + e.name + " twice", "restore");
        if (e.name == kManifest) manifest = std::move(e.data);
        else a.files[e.name] = std::move(e.data);
    }
    auto j = json_parse(manifest);
    if (!j.ok() || !(*j).is_object() || !(*j).find("sha256")) return R::fail(Errc::Corrupt, "the archive has no manifest", "restore");
    a.manifest.device_serial = (*j).get_string("device_serial");
    a.manifest.hardware_revision = (*j).get_string("hardware_revision");
    a.manifest.schema_version = (*j).get_string("schema_version");
    a.manifest.firmware_version = (*j).get_string("firmware_version");
    a.manifest.created_unix_s = int64_t((*j).get_number("created_unix_s"));
    for (const auto& kv : (*j).find("sha256")->members()) a.manifest.sha256[kv.first] = kv.second.as_string();

    if (a.files.empty()) return R::fail(Errc::Corrupt, "the archive is empty", "restore");
    for (const auto& kv : a.files)
    {
        auto it = a.manifest.sha256.find(kv.first);
        if (it == a.manifest.sha256.end()) return R::fail(Errc::Corrupt, kv.first + " is not in the manifest", "restore");
        if (it->second != crypto::sha256(kv.second).hex()) return R::fail(Errc::Corrupt, kv.first + " does not match its checksum", "restore");
    }
    if (a.manifest.sha256.size() != a.files.size()) return R::fail(Errc::Corrupt, "files are missing from the archive", "restore");
    if (a.manifest.hardware_revision != snap.hardware_revision) return R::fail(Errc::NotSupported, "the archive is for hardware revision '" + a.manifest.hardware_revision + "', this is '" + snap.hardware_revision + "'", "restore");
    const int theirs = std::atoi(a.manifest.schema_version.c_str());
    if (theirs < 1 || theirs > std::atoi(snap.schema_version.c_str())) return R::fail(Errc::VersionMismatch, "the archive has configuration schema " + a.manifest.schema_version + ", this system knows up to " + snap.schema_version, "restore");
    return R::good(std::move(a));
}

std::vector<PreviewEntry> BackupEngine::preview(const OpenArchive& archive, const FileSet& current)
{
    std::vector<PreviewEntry> out;
    for (const auto& kv : archive.files)
    {
        auto it = current.find(kv.first);
        if (it == current.end()) out.push_back({kv.first, "add", std::to_string(kv.second.size()) + " bytes"});
        else if (it->second == kv.second) out.push_back({kv.first, "unchanged", ""});
        else out.push_back({kv.first, "replace", std::to_string(it->second.size()) + " bytes become " + std::to_string(kv.second.size())});
    }
    for (const auto& kv : current)
        if (!archive.files.count(kv.first)) out.push_back({kv.first, "keep", "not in the archive"});
    return out;
}

Result<ArchiveInfo> BackupEngine::create(const Snapshot& snap, int64_t now_unix_s, uint32_t retain)
{
    using R = Result<ArchiveInfo>;
    if (now_unix_s < 0) now_unix_s = 0;
    auto blob = seal(snap, now_unix_s);
    if (!blob.ok()) return R::fail(blob.error);
    ArchiveInfo info;
    info.created_unix_s = now_unix_s;
    info.size_bytes = blob->size();
    info.sha256 = crypto::sha256(*blob).hex();
    info.name = "backup-" + std::to_string(now_unix_s) + ".abk";
    for (int n = 1; fs_.exists(fs_.join(dir_, info.name)); ++n) info.name = "backup-" + std::to_string(now_unix_s) + "-" + std::to_string(n) + ".abk";
    Error e = AtomicFile::write(fs_, fs_.join(dir_, info.name), *blob);
    if (!e.ok()) return R::fail(e);
    prune(retain, snap.budget_bytes);
    return R::good(std::move(info));
}

Result<std::string> BackupEngine::read(const std::string& name) const
{
    if (!valid_name(name)) return Result<std::string>::fail(Errc::InvalidArgument, "not an archive name", "backup");
    return fs_.read(fs_.join(dir_, name));
}

std::vector<ArchiveInfo> BackupEngine::list() const
{
    std::vector<ArchiveInfo> out;
    auto names = fs_.list_dir(dir_);
    if (!names.ok()) return out;
    for (const auto& n : *names)
    {
        auto blob = read(n);
        if (!blob.ok()) continue;
        out.push_back({n, blob->size(), crypto::sha256(*blob).hex(), stamp_of(n).first});
    }
    std::sort(out.begin(), out.end(), [](const ArchiveInfo& a, const ArchiveInfo& b) { return stamp_of(a.name) > stamp_of(b.name); });
    return out;
}

void BackupEngine::prune(uint32_t retain, uint64_t budget_bytes)
{
    uint64_t used = 0;
    size_t kept = 0;
    for (const auto& a : list())
    {
        used += a.size_bytes;
        const bool fits = kept < retain && (budget_bytes == 0 || used <= budget_bytes);
        if (kept == 0 || fits) ++kept;
        else (void)fs_.remove(fs_.join(dir_, a.name), false);
    }
}

// Sealed-box to HQ's public key (§7.10). See the header for the layout and
// why the ephemeral key matters.
static constexpr char kHqSealMagic[4] = {'A', 'H', 'Q', '1'};

/// @brief Seal plaintext to HQ's public key (ephemeral X25519 + AEAD).
/// @param plaintext Bytes to seal.
/// @return The sealed token, or an error when no HQ key is configured.
Result<std::string> BackupEngine::seal_for_hq(const std::string& plaintext) const
{
    if (opts_.hq_public_key.size() != 32)
        return Result<std::string>::fail(Errc::InvalidArgument,
                                         "no HQ public key configured: refusing to upload an "
                                         "archive unencrypted",
                                         "backup");
    auto rng = [](uint8_t* out, size_t n) { (void)crypto::random_bytes(out, n); };
    crypto::X25519Key eph = crypto::x25519_generate(rng);
    auto shared = crypto::x25519(eph.priv.data(), reinterpret_cast<const uint8_t*>(opts_.hq_public_key.data()));

    // Bind the ephemeral public key into the KDF so a shared secret cannot be
    // replayed under a different ephemeral key.
    std::string eph_pub(reinterpret_cast<const char*>(eph.pub.data()), 32);
    std::string key = crypto::hkdf_sha256(std::string(reinterpret_cast<const char*>(shared.data()), shared.size()), eph_pub, "arches-backup-hq-v1", 32);

    std::string out(kHqSealMagic, sizeof(kHqSealMagic));
    out += eph_pub;
    out += crypto::aead_seal(key, plaintext, rng);
    return Result<std::string>::good(std::move(out));
}

/// @brief Open an HQ-sealed token with HQ's private key.
/// @param sealed Token produced by seal_for_hq().
/// @param hq_private_key HQ's X25519 private key.
/// @return The plaintext, or an error.
Result<std::string> BackupEngine::open_from_hq(const std::string& sealed, const std::string& hq_private_key)
{
    // Present so the format is testable end to end on the device side: HQ runs
    // the same computation with its private key.
    if (hq_private_key.size() != 32) return Result<std::string>::fail(Errc::InvalidArgument, "bad HQ private key", "backup");
    if (sealed.size() < sizeof(kHqSealMagic) + 32 || std::memcmp(sealed.data(), kHqSealMagic, sizeof(kHqSealMagic)) != 0) return Result<std::string>::fail(Errc::Corrupt, "not an HQ-sealed archive", "backup");
    const std::string eph_pub = sealed.substr(sizeof(kHqSealMagic), 32);
    auto shared = crypto::x25519(reinterpret_cast<const uint8_t*>(hq_private_key.data()), reinterpret_cast<const uint8_t*>(eph_pub.data()));
    std::string key = crypto::hkdf_sha256(std::string(reinterpret_cast<const char*>(shared.data()), shared.size()), eph_pub, "arches-backup-hq-v1", 32);
    return crypto::aead_open(key, sealed.substr(sizeof(kHqSealMagic) + 32));
}

} // namespace domain
} // namespace backup
} // namespace instr
