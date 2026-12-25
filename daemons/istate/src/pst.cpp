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
 * @file daemons/istate/src/pst.cpp
 * @brief istate /pst persistent store implementation (REQ §6, R4): checksummed layouts, redundant copies, budgets, and corruption fallback.
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include "instr/istate/pst.h"

#include "instr/common/crypto.h"

#include <algorithm>

namespace instr
{
/// @brief istate: /pst owner, spoke orchestrator and HQ northbound bridge (R4, §7.1).
namespace istate
{

/// @copydoc daemon_name
bool daemon_name(const std::string& name)
{
    return !name.empty() && name.size() <= 32 && name.find_first_not_of("abcdefghijklmnopqrstuvwxyz") == std::string::npos;
}

/// @brief Where merged_defaults() is kept. A reset removes it with the documents.
static constexpr const char* kMergedDefaults = "system/.defaults";

/// @copydoc defaults_fingerprint
std::string defaults_fingerprint(const std::map<std::string, std::string>& defaults)
{
    std::string all;
    for (const auto& kv : defaults) all += kv.first + " " + std::to_string(kv.second.size()) + "\n" + kv.second;
    return crypto::sha256(all).hex();
}

/// @copydoc read_document
Result<ConfigDocument> read_document(const std::string& yaml, const std::string* origins, const std::string& source)
{
    auto doc = ConfigDocument::parse(yaml, JValue::object(), source);
    if (!doc.ok()) return doc;
    if (origins) { (*doc).load_origins_yaml(*origins); }
    else
    {
        // The header of every defaults file. to_yaml() writes no comments.
        const std::string first = yaml.substr(0, yaml.find('\n'));
        if (first.rfind("# ", 0) != 0 || first.find(" configuration (defaults") == std::string::npos) (*doc).load_origins_yaml("{}");
    }
    return doc;
}

/// @copydoc drop_retired_settings
void drop_retired_settings(const std::string& daemon, ConfigDocument* doc)
{
    static const std::map<std::string, std::vector<std::string>> retired = {
        {"istate", {"hq_endpoint"}},
        {"ota", {"swupdate_binary", "confirm_timeout_s", "tick_interval_s"}},
        {"backup", {"paths", "excludes", "destination", "local_dir"}},
    };
    auto it = retired.find(daemon);
    if (it == retired.end()) return;
    for (const auto& key : it->second) doc->drop(key);
}

// ---------------- BudgetManager ----------------

/// @brief Reserve bytes for a consumer; fails loudly when over budget.
/// @param consumer Consumer reserving space.
/// @param bytes Bytes to reserve.
/// @return True when allowed, or an error when over budget.
Result<bool> BudgetManager::reserve(const std::string& consumer, uint64_t bytes)
{
    const auto all = budgets();
    auto it = all.find(consumer);
    if (it == all.end()) return Result<bool>::good(true); // no budget configured
    uint64_t used = usage(consumer);
    if (used + bytes > it->second.limit_bytes) return Result<bool>::fail(Errc::BudgetExceeded, "budget exceeded for " + consumer + ": " + std::to_string(used + bytes) + " > " + std::to_string(it->second.limit_bytes), "BudgetManager::reserve");
    return Result<bool>::good(true);
}

/// @brief Consumers over their 80% warning line.
/// @return Consumers over their 80% warning line.
std::vector<std::string> BudgetManager::over_warning() const
{
    std::vector<std::string> out;
    for (const auto& kv : budgets())
    {
        uint64_t used = usage(kv.first);
        if (kv.second.limit_bytes > 0 && double(used) >= double(kv.second.limit_bytes) * kv.second.alarm_at_pct) out.push_back(kv.first);
    }
    return out;
}

/// @brief Consumers over their hard limit.
/// @return Consumers over their hard limit.
std::vector<std::string> BudgetManager::over_limit() const
{
    std::vector<std::string> out;
    for (const auto& kv : budgets())
    {
        uint64_t used = usage(kv.first);
        if (kv.second.limit_bytes > 0 && used > kv.second.limit_bytes) out.push_back(kv.first);
    }
    return out;
}

// ---------------- PstStore ----------------

/// @brief Mount and validate /pst with checksum fallback to redundant copies.
/// @return The mount-and-validate report.
PstStore::MountReport PstStore::mount()
{
    MountReport rep;
    {
        std::lock_guard<std::mutex> lk(mem_mu_);
        docs_.clear();
        schema_version_.clear();
    }
    fs_.mkdirs(root_);
    fs_.mkdirs(path("system"));
    // The other daemons' directories belong to them; tmpfiles.d creates those.
    fs_.mkdirs(path("state/istate"));

    rep.virgin = !fs_.exists(path("system/.schema-version"));

    // Validate every protected file; fall back to the redundant copy on
    // corruption. Unrecoverable files are reported, never fatal (§11).
    auto walk = [&](const std::string& rel) {
        auto entries = fs_.list_dir(path(rel));
        if (!entries.ok()) return;
        for (const auto& name : *entries)
        {
            if (name.rfind(".checksum") != std::string::npos || name.rfind(".bak") != std::string::npos) continue;
            std::string rel_file = rel.empty() ? name : rel + "/" + name;
            auto content = AtomicFile::read_protected(fs_, path(rel_file));
            if (content.ok()) continue;
            auto bak = fs_.read(path(rel_file) + ".bak");
            if (bak.ok()) { rep.recovered_from_backup.push_back(rel_file); }
            else { rep.corrupt.push_back(rel_file); }
        }
    };
    auto sys = fs_.list_dir(path("system"));
    if (sys.ok())
    {
        for (const auto& d : *sys)
        {
            auto sub = fs_.list_dir(path("system/" + d));
            if (sub.ok()) walk("system/" + d);
        }
    }
    rep.ok = true;
    return rep;
}

/// @brief Seed system/ from the shipped default YAML set.
/// @param daemon_default_yaml Image default YAML per daemon.
Error PstStore::seed_defaults(const std::map<std::string, std::string>& daemon_default_yaml)
{
    Batch all(*this);
    for (const auto& kv : daemon_default_yaml)
    {
        std::string dir = path("system/" + kv.first);
        fs_.mkdirs(dir);
        auto doc = ConfigDocument::parse(kv.second, JValue::object(), "defaults/" + kv.first);
        if (!doc.ok()) return doc.error;
        Error e = write_protected("system/" + kv.first + "/origins.yaml", (*doc).origins_to_yaml());
        if (e.ok()) e = write_protected("system/" + kv.first + "/config.yaml", kv.second);
        if (!e.ok()) return e;
    }
    if (Error e = set_merged_defaults(defaults_fingerprint(daemon_default_yaml)); !e.ok()) return e;
    // Last: without it the next start seeds again.
    if (!fs_.exists(path("system/.schema-version"))) return set_schema_version(kConfigSchemaVersion);
    return Error::none();
}

/// @brief Load a daemon's configuration document.
/// @param daemon Daemon whose config to read.
/// @return The config document, or an error.
Result<ConfigDocument> PstStore::load_config(const std::string& daemon) const
{
    if (!daemon_name(daemon)) return Result<ConfigDocument>::fail(Errc::InvalidArgument, "unknown daemon");
    auto text = read_protected("system/" + daemon + "/config.yaml");
    if (!text.ok()) return Result<ConfigDocument>::fail(text.error);
    const std::string sidecar = "system/" + daemon + "/origins.yaml";
    auto origins = read_protected(sidecar);
    // One that is there and cannot be read is not the same as none.
    const bool lost = !origins.ok() && (exists(sidecar) || exists(sidecar + ".bak") || exists(sidecar + ".checksum"));
    const std::string none;
    // Schema validation happens in the config service (daemon-specific schema);
    // here we parse raw.
    auto parsed = read_document(*text, origins.ok() ? &*origins : lost ? &none : nullptr, "system/" + daemon + "/config.yaml");
    if (!parsed.ok()) return parsed;
    drop_retired_settings(daemon, &*parsed);
    return parsed;
}

/// @copydoc config
Result<ConfigDocument> PstStore::config(const std::string& daemon) const
{
    uint64_t seen;
    {
        std::lock_guard<std::mutex> lk(mem_mu_);
        auto it = docs_.find(daemon);
        if (it != docs_.end()) return Result<ConfigDocument>::good(it->second);
        seen = writes_;
    }
    auto doc = load_config(daemon);
    std::lock_guard<std::mutex> lk(mem_mu_);
    if (doc.ok() && dirty_.empty() && writes_ == seen) docs_.emplace(daemon, *doc);
    return doc;
}

/// @brief Keep changed documents out of sight.
/// @param pst Store that is about to be written.
PstStore::Batch::Batch(PstStore& pst) : pst_(pst)
{
    std::lock_guard<std::mutex> lk(pst_.mem_mu_);
    ++pst_.batches_;
}

/// @brief Show them, when this is the outermost batch.
PstStore::Batch::~Batch()
{
    {
        std::lock_guard<std::mutex> lk(pst_.mem_mu_);
        if (--pst_.batches_ > 0) return;
    }
    pst_.publish();
}

/// @brief A file is about to change; note whose document that is.
/// @param rel_path File below the root.
void PstStore::changing(const std::string& rel_path)
{
    const size_t dir = rel_path.find('/'), file = rel_path.rfind('/');
    if (dir == file || rel_path.compare(0, dir, "system") != 0) return;
    const std::string name = rel_path.substr(file + 1);
    if (name != "config.yaml" && name != "origins.yaml") return;
    std::lock_guard<std::mutex> lk(mem_mu_);
    dirty_.insert(rel_path.substr(dir + 1, file - dir - 1));
    ++writes_;
}

/// @brief Read the changed documents back and show them all at once.
///
/// Read back, because a write that failed may have replaced the file or not.
void PstStore::publish()
{
    std::set<std::string> names;
    {
        std::lock_guard<std::mutex> lk(mem_mu_);
        if (dirty_.empty() || batches_ > 0) return;
        names = dirty_;
    }
    std::map<std::string, ConfigDocument> now;
    for (const auto& n : names)
        if (auto doc = load_config(n); doc.ok()) now[n] = *doc;
    std::lock_guard<std::mutex> lk(mem_mu_);
    for (const auto& n : names)
    {
        docs_.erase(n);
        dirty_.erase(n);
    }
    docs_.insert(now.begin(), now.end());
    ++writes_;
}

/// @brief Persist a daemon's configuration atomically (checksum + .bak).
/// @param daemon Daemon whose config to write.
/// @param doc Document to persist.
Error PstStore::save_config(const std::string& daemon, const ConfigDocument& doc)
{
    if (!daemon_name(daemon)) return Error::make(Errc::InvalidArgument, "unknown daemon", "config");
    Batch both(*this);
    fs_.mkdirs(path("system/" + daemon));
    // Origins first: a power cut in between must not leave an edit that looks like a default.
    Error e = write_protected("system/" + daemon + "/origins.yaml", doc.origins_to_yaml());
    if (!e.ok()) return e;
    return write_protected("system/" + daemon + "/config.yaml", doc.to_yaml());
}

/// @brief Read a protected file with .bak fallback.
/// @param rel_path Protected file to read.
/// @return Verified contents (with .bak fallback), or an error.
Result<std::string> PstStore::read_protected(const std::string& rel_path) const
{
    return AtomicFile::read_protected(fs_, path(rel_path));
}

/// @brief Write a protected file atomically.
/// @param rel_path Protected file to write.
/// @param data Complete contents to write.
Error PstStore::write_protected(const std::string& rel_path, const std::string& data)
{
    size_t pos = rel_path.find_last_of('/');
    if (pos != std::string::npos) fs_.mkdirs(path(rel_path.substr(0, pos)));
    changing(rel_path);
    const Error e = AtomicFile::write_protected(fs_, path(rel_path), data);
    publish();
    return e;
}

/// @copydoc remove_protected
Error PstStore::remove_protected(const std::string& rel_path)
{
    const std::string file = path(rel_path), backup = AtomicFile::backup_path(file);
    changing(rel_path);
    Error e;
    for (const std::string& f : {file, AtomicFile::checksum_path(file), backup, AtomicFile::checksum_path(backup)})
        if (e.ok() && fs_.exists(f)) e = fs_.remove(f, false);
    publish();
    return e;
}

/// @brief Current schema version.
/// @return The schema version recorded on disk.
std::string PstStore::schema_version() const
{
    {
        std::lock_guard<std::mutex> lk(mem_mu_);
        if (!schema_version_.empty()) return schema_version_;
    }
    auto txt = read_protected("system/.schema-version");
    if (!txt.ok()) return "0";
    std::string s = *txt;
    while (!s.empty() && (s.back() == '\n' || s.back() == ' ')) s.pop_back();
    std::lock_guard<std::mutex> lk(mem_mu_);
    if (schema_version_.empty()) schema_version_ = s; // else a newer one was set meanwhile
    return schema_version_;
}

/// @brief Record a new schema version.
/// @param v Schema version to record.
Error PstStore::set_schema_version(const std::string& v)
{
    const Error e = write_protected("system/.schema-version", v + "\n");
    std::lock_guard<std::mutex> lk(mem_mu_);
    schema_version_ = e.ok() ? v : ""; // after a failure the file knows
    return e;
}

/// @copydoc merged_defaults
std::string PstStore::merged_defaults() const
{
    auto text = read_protected(kMergedDefaults);
    return text.ok() ? *text : "";
}

/// @copydoc set_merged_defaults
Error PstStore::set_merged_defaults(const std::string& fingerprint)
{
    return write_protected(kMergedDefaults, fingerprint);
}

/// @copydoc order_system_reset
Error PstStore::order_system_reset(const std::string& actor)
{
    fs_.mkdirs(path("system"));
    JValue o = JValue::object();
    o.set("actor", JValue(actor));
    return AtomicFile::write(fs_, path(kSystemResetMarker), o.dump());
}

/// @copydoc system_reset_ordered
bool PstStore::system_reset_ordered() const
{
    return fs_.exists(path(kSystemResetMarker));
}

/// @copydoc system_reset_done
Result<std::string> PstStore::system_reset_done() const
{
    if (!fs_.exists(path(kSystemResetDone))) return Result<std::string>::fail(Errc::NotFound, "no system reset", kSystemResetDone);
    auto text = fs_.read(path(kSystemResetDone));
    auto o = text.ok() ? json_parse(*text) : Result<JValue>::fail(text.error);
    return Result<std::string>::good(o.ok() ? o->get_string("actor") : "");
}

/// @copydoc forget_system_reset
void PstStore::forget_system_reset()
{
    fs_.remove(path(kSystemResetDone), false);
}

/// @brief Leave the order for a factory reset to the next boot.
Error PstStore::order_factory_reset()
{
    fs_.mkdirs(path("system"));
    return AtomicFile::write(fs_, path(kFactoryResetMarker), "ordered\n");
}

/// @brief True while an ordered factory reset has not happened.
bool PstStore::factory_reset_ordered() const
{
    return fs_.exists(path(kFactoryResetMarker));
}

} // namespace istate
} // namespace instr