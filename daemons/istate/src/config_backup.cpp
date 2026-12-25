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
 * @file daemons/istate/src/config_backup.cpp
 * @brief what goes into a backup, and putting it back all at once (REQ §7.10, §6)
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include "instr/istate/config_backup.h"

#include <algorithm>

#include "instr/common/atomic_file.h"
#include "instr/common/config.h"
#include "instr/common/crypto.h"
#include "instr/istate/orchestrator.h"

namespace instr
{
/// @brief istate: /pst owner, spoke orchestrator and HQ northbound bridge (R4, §7.1).
namespace istate
{

namespace
{
constexpr char kKeyFile[] = "factory/backup.key";

/// @brief Every daemon that has a configuration.
std::vector<std::string> configured_daemons()
{
    std::vector<std::string> out = startup_order();
    out.push_back("istate");
    return out;
}

/// @brief Split "<daemon>/<file>" when it names a configuration file.
/// @param name Name to split.
/// @param daemon Receives the daemon.
/// @param file Receives the file.
/// @return False for any other name.
bool split_name(const std::string& name, std::string* daemon, std::string* file)
{
    const size_t slash = name.find('/');
    if (slash == std::string::npos) return false;
    *daemon = name.substr(0, slash);
    *file = name.substr(slash + 1);
    const auto known = configured_daemons();
    return std::find(known.begin(), known.end(), *daemon) != known.end() && (*file == "config.yaml" || *file == "origins.yaml");
}
} // namespace

/// @brief Check an origins sidecar.
/// @param name File name, for the message.
/// @param text Its contents.
/// @return ok(), or what is wrong with it.
static Error origins_problem(const std::string& name, const std::string& text)
{
    auto j = json_from_yaml_text(text);
    if (!j.ok()) return j.error;
    for (const auto& o : (*j).members())
        if (!o.second.is_string() || !origin_from_name(o.second.as_string()).ok()) return Error::make(Errc::InvalidArgument, name + ": unknown origin of " + o.first, "restore");
    return Error::none();
}

Result<ConfigBackup::Files> ConfigBackup::snapshot() const
{
    Files out;
    for (const auto& d : configured_daemons())
    {
        const std::string config = "system/" + d + "/config.yaml", origins = "system/" + d + "/origins.yaml";
        if (!fs_.exists(pst_.path(config))) continue;
        auto text = pst_.read_protected(config);
        if (!text.ok()) return Result<Files>::fail(text.error);
        out[d + "/config.yaml"] = *text;
        if (!fs_.exists(pst_.path(origins))) continue;
        auto side = pst_.read_protected(origins);
        if (!side.ok()) return Result<Files>::fail(side.error);
        out[d + "/origins.yaml"] = *side;
    }
    return Result<Files>::good(std::move(out));
}

Result<std::string> ConfigBackup::archive_key()
{
    std::lock_guard<std::mutex> lk(mu_);
    if (fs_.exists(pst_.path(kKeyFile)))
    {
        auto hex = pst_.read_protected(kKeyFile);
        auto key = hex.ok() ? crypto::hex_decode(*hex) : hex;
        // Never replaced by a new one: that would make every archive useless.
        if (!key.ok() || key->size() != 32) return Result<std::string>::fail(Errc::Corrupt, "the backup key is unreadable", kKeyFile);
        return key;
    }
    uint8_t raw[32];
    Error e = crypto::random_bytes(raw, sizeof(raw));
    if (!e.ok()) return Result<std::string>::fail(e);
    const std::string key(reinterpret_cast<const char*>(raw), sizeof(raw));
    e = pst_.write_protected(kKeyFile, crypto::hex_encode(key));
    return e.ok() ? Result<std::string>::good(key) : Result<std::string>::fail(e);
}

Error ConfigBackup::validate(const Files& files) const
{
    if (files.empty()) return Error::make(Errc::InvalidArgument, "nothing to restore", "restore");
    for (const auto& kv : files)
    {
        std::string daemon, file;
        if (!split_name(kv.first, &daemon, &file)) return Error::make(Errc::InvalidArgument, "'" + kv.first + "' does not belong in a backup", "restore");
        if (file == "config.yaml")
        {
            JValue schema = JValue::object();
            if (schemas_)
            {
                auto s = schemas_(daemon);
                if (!s.ok()) return s.error;
                schema = *s;
            }
            auto doc = ConfigDocument::parse(kv.second, JValue::object(), kv.first);
            if (!doc.ok()) return doc.error;
            drop_retired_settings(daemon, &*doc); // the archive may come from an earlier release
            doc = ConfigDocument::parse((*doc).to_yaml(), schema, kv.first);
            if (!doc.ok()) return doc.error;
            continue;
        }
        if (!files.count(daemon + "/config.yaml")) return Error::make(Errc::InvalidArgument, kv.first + " has no configuration beside it", "restore");
        // Unreadable origins would turn an operator's settings into defaults that HQ may overwrite.
        Error e = origins_problem(kv.first, kv.second);
        if (!e.ok()) return e;
    }
    return Error::none();
}

ConfigBackup::Files ConfigBackup::carried_over(Files files, const std::map<std::string, std::string>& defaults) const
{
    for (const auto& d : defaults)
    {
        const auto config = files.find(d.first + "/config.yaml"), side = files.find(d.first + "/origins.yaml");
        if (config == files.end()) continue;
        auto shipped = ConfigDocument::parse(d.second, JValue::object(), "defaults/" + d.first);
        auto doc = read_document(config->second, side != files.end() ? &side->second : nullptr, config->first);
        // A sidecar with an error in it is refused, not repaired.
        if (!shipped.ok() || (*shipped).values().empty() || !doc.ok() || (side != files.end() && !origins_problem(side->first, side->second).ok())) continue;
        drop_retired_settings(d.first, &*doc);
        if ((*doc).merge_release(*shipped).empty()) continue;
        files[d.first + "/config.yaml"] = (*doc).to_yaml();
        files[d.first + "/origins.yaml"] = (*doc).origins_to_yaml();
    }
    return files;
}

Result<std::map<std::string, ConfigDocument>> ConfigBackup::documents(const Files& files) const
{
    using R = Result<std::map<std::string, ConfigDocument>>;
    Error e = validate(files);
    if (!e.ok()) return R::fail(e);
    std::map<std::string, ConfigDocument> out;
    std::string daemon, file;
    for (const auto& kv : files)
    {
        if (!split_name(kv.first, &daemon, &file) || file != "config.yaml") continue;
        auto side = files.find(daemon + "/origins.yaml");
        auto doc = read_document(kv.second, side != files.end() ? &side->second : nullptr, kv.first);
        if (!doc.ok()) return R::fail(doc.error);
        out[daemon] = *doc;
    }
    return R::good(std::move(out));
}

Error ConfigBackup::commit(const Files& files, const std::string& schema_version)
{
    Error e = validate(files);
    if (!e.ok()) return e;
    std::lock_guard<std::mutex> lk(mu_);
    auto now = snapshot();
    if (!now.ok()) now = Result<Files>::good({}); // a damaged configuration is a reason to restore
    Change to, back;
    to.write = files;
    to.schema_version = schema_version;
    back.schema_version = pst_.schema_version();
    for (const auto& kv : files)
    {
        const std::string origins = kv.first.substr(0, kv.first.find('/')) + "/origins.yaml";
        for (const std::string& name : {kv.first, origins})
        {
            auto old = now->find(name);
            if (old != now->end()) back.write[name] = old->second;
            else back.remove.push_back(name);
        }
        if (!files.count(origins)) to.remove.push_back(origins);
    }
    PstStore::Batch all(pst_);
    e = run(to);
    if (e.ok() || !fs_.exists(journal())) return e; // done, or not begun
    Error undo = run(back);
    return undo.ok() ? e : Error::make(Errc::Io, "the restore stopped half way (" + e.message + "); it is completed at the next start", "restore");
}

Error ConfigBackup::run(const Change& c)
{
    JValue j = JValue::object();
    JValue write = JValue::object();
    for (const auto& kv : c.write) write.set(kv.first, JValue(kv.second));
    j.set("write", write);
    JValue remove = JValue::array();
    for (const auto& n : c.remove) remove.push(JValue(n));
    j.set("remove", remove);
    j.set("schema_version", JValue(c.schema_version));
    // From the moment this file is in place the change happens, power cut or not.
    Error e = AtomicFile::write(fs_, journal(), j.dump());
    if (e.ok()) e = apply(c);
    return e.ok() ? fs_.remove(journal(), false) : e;
}

Error ConfigBackup::apply(const Change& c)
{
    for (const auto& n : c.remove)
    {
        Error e = pst_.remove_protected("system/" + n);
        if (!e.ok()) return e;
    }
    for (const auto& kv : c.write)
    {
        Error e = pst_.write_protected("system/" + kv.first, kv.second);
        if (!e.ok()) return e;
    }
    return pst_.set_schema_version(c.schema_version);
}

Result<bool> ConfigBackup::finish_pending()
{
    std::lock_guard<std::mutex> lk(mu_);
    if (!fs_.exists(journal())) return Result<bool>::good(false);
    auto text = fs_.read(journal());
    auto j = text.ok() ? json_parse(*text) : Result<JValue>::fail(text.error);
    if (!j.ok()) return Result<bool>::fail(j.error);
    Change c;
    c.schema_version = (*j).get_string("schema_version");
    std::string d, f;
    if (const JValue* w = (*j).find("write"))
        for (const auto& kv : w->members())
            if (split_name(kv.first, &d, &f)) c.write[kv.first] = kv.second.as_string();
    if (const JValue* r = (*j).find("remove"))
        for (const auto& n : r->items())
            if (split_name(n.as_string(), &d, &f)) c.remove.push_back(n.as_string());
    Error e = apply(c);
    if (e.ok()) e = fs_.remove(journal(), false);
    return e.ok() ? Result<bool>::good(true) : Result<bool>::fail(e);
}

} // namespace istate
} // namespace instr
