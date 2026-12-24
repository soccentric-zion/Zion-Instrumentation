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
 * @file daemons/istate/src/pst.cpp
 * @brief istate /pst persistent store implementation (REQ §6, R4): checksummed layouts, redundant copies, budgets, and corruption fallback.
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include "instr/istate/pst.h"

#include <algorithm>

namespace instr
{
/// @brief istate: /pst owner, spoke orchestrator and HQ northbound bridge (R4, §7.1).
namespace istate
{

// ---------------- BudgetManager ----------------

/// @brief Reserve bytes for a consumer; fails loudly when over budget.
/// @param consumer Consumer reserving space.
/// @param bytes Bytes to reserve.
/// @return True when allowed, or an error when over budget.
Result<bool> BudgetManager::reserve(const std::string& consumer, uint64_t bytes)
{
    auto it = budgets_.find(consumer);
    if (it == budgets_.end()) return Result<bool>::good(true); // no budget configured
    uint64_t used = usage(consumer);
    if (used + bytes > it->second.limit_bytes) return Result<bool>::fail(Errc::BudgetExceeded, "budget exceeded for " + consumer + ": " + std::to_string(used + bytes) + " > " + std::to_string(it->second.limit_bytes), "BudgetManager::reserve");
    return Result<bool>::good(true);
}

/// @brief Consumers over their 80% warning line.
/// @return Consumers over their 80% warning line.
std::vector<std::string> BudgetManager::over_warning() const
{
    std::vector<std::string> out;
    for (const auto& kv : budgets_)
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
    for (const auto& kv : budgets_)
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
    for (const auto& kv : daemon_default_yaml)
    {
        std::string dir = path("system/" + kv.first);
        fs_.mkdirs(dir);
        Error e = write_protected("system/" + kv.first + "/config.yaml", kv.second);
        if (!e.ok()) return e;
    }
    if (!fs_.exists(path("system/.schema-version"))) return set_schema_version("1");
    return Error::none();
}

/// @brief Load a daemon's configuration document.
/// @param daemon Daemon whose config to read.
/// @return The config document, or an error.
Result<ConfigDocument> PstStore::load_config(const std::string& daemon) const
{
    auto text = read_protected("system/" + daemon + "/config.yaml");
    if (!text.ok()) return Result<ConfigDocument>::fail(text.error);
    // Origins sidecar.
    auto origins_txt = fs_.read(path("system/" + daemon + "/origins.yaml"));
    // Schema validation happens in the config service (daemon-specific schema);
    // here we parse raw.
    auto j = json_from_yaml_text(*text);
    if (!j.ok()) return Result<ConfigDocument>::fail(j.error);
    ConfigDocument doc;
    auto parsed = ConfigDocument::parse(*text, JValue::object(), "system/" + daemon + "/config.yaml");
    if (!parsed.ok()) return parsed;
    if (origins_txt.ok()) (*parsed).load_origins_yaml(*origins_txt);
    return parsed;
}

/// @brief Persist a daemon's configuration atomically (checksum + .bak).
/// @param daemon Daemon whose config to write.
/// @param doc Document to persist.
Error PstStore::save_config(const std::string& daemon, const ConfigDocument& doc)
{
    fs_.mkdirs(path("system/" + daemon));
    Error e = write_protected("system/" + daemon + "/config.yaml", doc.to_yaml());
    if (!e.ok()) return e;
    return write_protected("system/" + daemon + "/origins.yaml", doc.origins_to_yaml());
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
    return AtomicFile::write_protected(fs_, path(rel_path), data);
}

/// @brief Current on-disk schema version.
/// @return The schema version recorded on disk.
std::string PstStore::schema_version() const
{
    auto txt = read_protected("system/.schema-version");
    if (!txt.ok()) return "0";
    std::string s = *txt;
    while (!s.empty() && (s.back() == '\n' || s.back() == ' ')) s.pop_back();
    return s;
}

/// @brief Record a new schema version.
/// @param v Schema version to record.
Error PstStore::set_schema_version(const std::string& v)
{
    return write_protected("system/.schema-version", v + "\n");
}

/// @brief Merge a release's defaults, preserving existing values by origin.
/// @param new_defaults Release default YAML per daemon.
/// @return The added paths.
std::vector<std::string> PstStore::migrate(const std::map<std::string, std::string>& new_defaults)
{
    std::vector<std::string> added;
    for (const auto& kv : new_defaults)
    {
        std::string cfg_path = "system/" + kv.first + "/config.yaml";
        ConfigDocument existing;
        if (fs_.exists(path(cfg_path)))
        {
            // load_config, not a bare parse: it also reads the origins sidecar.
            // Parsing the YAML alone drops every origin to default, so after one
            // update an operator's edits would look like shipped defaults and the
            // next HQ push would be free to overwrite them (§9).
            auto cur = load_config(kv.first);
            if (cur.ok()) existing = *cur;
        }
        auto defaults = ConfigDocument::parse(kv.second, JValue::object(), "defaults/" + kv.first);
        if (!defaults.ok()) continue;
        auto added_paths = existing.merge_release(*defaults);
        for (const auto& p : added_paths) added.push_back(kv.first + "/" + p);
        if (!added_paths.empty()) save_config(kv.first, existing);
    }
    return added;
}

/// @brief Remove everything inside a directory, keeping the directory itself.
///
/// On a device the directories under /pst are created by tmpfiles.d inside a
/// root-owned parent, so istate can empty its own but not remove them.
/// @param rel Directory under the /pst root.
/// @return ok(), or the first error.
Error PstStore::clear_dir(const std::string& rel)
{
    auto entries = fs_.list_dir(path(rel));
    if (!entries.ok()) return entries.error;
    Error first = Error::none();
    for (const auto& name : *entries)
    {
        Error e = fs_.remove(path(rel + "/" + name), true);
        if (!e.ok() && first.ok()) first = e;
    }
    return first;
}

/// @brief Empty every state directory istate has access to.
/// @return ok(), or an error when istate's own state could not be removed.
Error PstStore::clear_state()
{
    auto entries = fs_.list_dir(path("state"));
    if (!entries.ok()) return entries.error;
    for (const auto& name : *entries)
    {
        if (name == "istate") continue;
        // On a device this directory is private to another daemon.
        (void)clear_dir("state/" + name);
    }
    return fs_.exists(path("state/istate")) ? clear_dir("state/istate") : Error::none();
}

/// @brief System reset: wipe system/ and state/, keep factory/ and backup/.
/// @param defaults Image defaults for reseeding system/.
Error PstStore::system_reset(const std::map<std::string, std::string>& defaults)
{
    Error e = clear_dir("system");
    if (!e.ok()) return e;
    e = clear_state();
    if (!e.ok()) return e;
    fs_.mkdirs(path("state/istate"));
    return seed_defaults(defaults);
}

/// @brief Factory reset: wipe everything (explicitly gated).
Error PstStore::factory_reset()
{
    // The caller gates this (ResetRequest.confirmation == "FACTORY-RESET").
    Error e = clear_dir("system");
    if (!e.ok()) return e;
    e = clear_state();
    if (!e.ok()) return e;
    if (fs_.exists(path("factory")))
    {
        e = clear_dir("factory");
        if (!e.ok()) return e;
    }
    (void)clear_dir("backup"); // private to the backup daemon on a device
    fs_.mkdirs(path("system"));
    fs_.mkdirs(path("state/istate"));
    return Error::none();
}

} // namespace istate
} // namespace instr