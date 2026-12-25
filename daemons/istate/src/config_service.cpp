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
 * @file daemons/istate/src/config_service.cpp
 * @brief istate configuration service implementation (REQ §9, §10): origin tracking, signed HQ push verification, audit trail, and drift reporting.
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include "instr/istate/config_service.h"

#include <cmath>

namespace instr
{
/// @brief istate: /pst owner, spoke orchestrator and HQ northbound bridge (R4, §7.1).
namespace istate
{

// ---------------- AuditLog ----------------

/// @brief Append a stamped audit entry (bounded).
/// @param actor Who performed the action.
/// @param source Where it came from.
/// @param action Action kind.
/// @param detail_json Action detail.
/// @param ts Clock for stamping.
void AuditLog::append(const std::string& actor, const std::string& source, const std::string& action, const std::string& detail_json, TimeSource& ts)
{
    std::lock_guard<std::mutex> lk(mu_);
    AuditEntry e;
    e.seq = next_seq_++;
    e.wall_unix_s = ts.wall_ns() / 1'000'000'000ll;
    e.actor = actor;
    e.source = source;
    e.action = action;
    e.detail_json = detail_json;
    entries_.push_back(e);
    while (entries_.size() > max_entries_) entries_.pop_front();
}

/// @brief Persist the audit log atomically.
Error AuditLog::persist()
{
    // One write at a time, each with everything appended by then.
    std::lock_guard<std::mutex> one(file_mu_);
    std::string text;
    for (const auto& e : entries()) { text += std::to_string(e.seq) + "\t" + std::to_string(e.wall_unix_s) + "\t" + e.actor + "\t" + e.source + "\t" + e.action + "\t" + e.detail_json + "\n"; }
    return AtomicFile::write(fs_, path_, text);
}

/// @brief Load the audit log from disk.
Error AuditLog::load()
{
    std::lock_guard<std::mutex> one(file_mu_);
    auto txt = fs_.read(path_);
    if (!txt.ok()) return Error::none();
    std::lock_guard<std::mutex> lk(mu_);
    entries_.clear();
    size_t pos = 0;
    while (pos < txt->size())
    {
        size_t nl = txt->find('\n', pos);
        if (nl == std::string::npos) nl = txt->size();
        std::string line = txt->substr(pos, nl - pos);
        pos = nl + 1;
        // seq \t wall \t actor \t source \t action \t detail
        std::vector<std::string> f;
        size_t p = 0;
        while (true)
        {
            size_t t = line.find('\t', p);
            if (t == std::string::npos)
            {
                f.push_back(line.substr(p));
                break;
            }
            f.push_back(line.substr(p, t - p));
            p = t + 1;
        }
        if (f.size() < 6) continue;
        AuditEntry e;
        try
        {
            e.seq = std::stoull(f[0]);
            e.wall_unix_s = std::stoll(f[1]);
        }
        catch (...)
        {
            continue;
        }
        e.actor = f[2];
        e.source = f[3];
        e.action = f[4];
        e.detail_json = f[5];
        entries_.push_back(e);
        next_seq_ = std::max(next_seq_, e.seq + 1);
    }
    return Error::none();
}

// ---------------- ConfigService ----------------

/// @copydoc without_secrets
ConfigDocument without_secrets(const ConfigDocument& doc)
{
    ConfigDocument out = doc;
    for (const auto& kv : doc.values())
    {
        const std::string key = kv.first.substr(kv.first.rfind('.') + 1);
        if ((key == "psk" || key == "preshared_key") && !doc.get_string(kv.first).empty()) out.set(kv.first, "********", doc.origin_of(kv.first));
    }
    return out;
}

/// @brief Load a daemon's effective config.
/// @param daemon Daemon to read.
/// @return The effective config, or an error.
Result<ConfigDocument> ConfigService::get(const std::string& daemon) const
{
    return pst_.config(daemon);
}

/// @brief Render the drift report (effective vs delivered) as JSON.
/// @param daemon Daemon to report on.
/// @return The drift report as JSON.
std::string ConfigService::drift_report_json(const std::string& daemon) const
{
    auto doc = get(daemon);
    if (!doc.ok()) return "{}";
    doc = Result<ConfigDocument>::good(without_secrets(*doc));
    JValue j = JValue::object();
    JValue vals = JValue::object();
    JValue origins = JValue::object();
    for (const auto& kv : (*doc).values())
    {
        // Typed projection: numbers as numbers, booleans as booleans.
        try
        {
            const std::string& v = kv.second;
            if (v == "true" || v == "false")
                vals.set(kv.first, JValue(v == "true"));
            else
            {
                double d = std::stod(v, nullptr);
                vals.set(kv.first, JValue(d));
            }
        }
        catch (...)
        {
            vals.set(kv.first, JValue(kv.second));
        }
        origins.set(kv.first, JValue(origin_name((*doc).origin_of(kv.first))));
    }
    j.set("daemon", JValue(daemon));
    j.set("effective", vals);
    j.set("origins", origins);
    j.set("schema_version", JValue(pst_.schema_version()));
    return j.dump();
}

/// @brief Check a document against a schema.
/// @param rules The schema; empty accepts everything.
/// @param doc The document.
/// @return One line per problem.
static std::vector<std::string> violations(const JValue& rules, const JValue& doc)
{
    std::vector<JsonValidator::Issue> issues;
    std::vector<std::string> out;
    if (rules.size() > 0 && !JsonValidator::validate(rules, doc, &issues))
        for (const auto& is : issues) out.push_back("[" + is.path + "] " + is.message);
    return out;
}

/// @copydoc problems
std::vector<std::string> ConfigService::problems(const std::string& daemon, const ConfigDocument& doc) const
{
    auto whole = json_from_yaml_text(doc.to_yaml());
    if (!whole.ok()) return {whole.error.str()};
    auto schema = schemas_.find(daemon);
    auto out = schema != schemas_.end() && schema->second.is_object() ? violations(schema->second, *whole) : std::vector<std::string>{};
    auto rules = validators_.find(daemon);
    if (out.empty() && rules != validators_.end()) out = rules->second(*whole);
    return out;
}

/// @brief Merge a document over the one in force and check the outcome.
/// @param daemon Target daemon.
/// @param yaml_text Incoming YAML; may hold a part only.
/// @param origin Claimed origin of the values.
/// @param force Overwrite protected local keys when true.
/// @param current Document in force, null when there is none.
/// @param rejected Receives the protected paths that were kept.
/// @return The document to store, or what is wrong with it.
Result<ConfigDocument> ConfigService::merge(const std::string& daemon, const std::string& yaml_text, Origin origin, bool force, const ConfigDocument* current, std::vector<std::string>* rejected) const
{
    // main() installs a schema for every daemon there is.
    const bool known = schemas_.empty() || schemas_.count(daemon) || current;
    if (!daemon_name(daemon) || !known) return Result<ConfigDocument>::fail(Errc::InvalidArgument, "unknown daemon");
    // Merging into nothing would drop every other setting without a word.
    if (!current && !force && pst_.exists("system/" + daemon + "/config.yaml")) return Result<ConfigDocument>::fail(Errc::InvalidArgument, "the stored configuration is damaged; force the change, or reset, to start from this document");
    // An incoming document may hold a part only, so `required` is checked on
    // the merged one.
    auto sit = schemas_.find(daemon);
    const JValue schema = sit != schemas_.end() && sit->second.is_object() ? sit->second : JValue::object();
    JValue partial = JValue::object();
    for (const auto& m : schema.members())
        if (m.first != "required") partial.set(m.first, m.second);
    auto refused = [&](const std::vector<std::string>& problems) {
        std::string text = "configuration rejected (" + daemon + "):";
        for (const auto& p : problems) text += " " + p + ";";
        return Result<ConfigDocument>::fail(Errc::InvalidArgument, text);
    };
    auto parsed = json_from_yaml_text(yaml_text);
    if (!parsed.ok()) return Result<ConfigDocument>::fail(parsed.error);
    auto wrong = violations(partial, *parsed);
    if (!wrong.empty()) return refused(wrong);
    auto incoming = ConfigDocument::parse(yaml_text, JValue::object(), daemon);
    if (!incoming.ok()) return incoming;
    // Without a document in force everything comes from the caller.
    ConfigDocument merged = current ? *current : ConfigDocument::empty();
    *rejected = merged.merge_from(*incoming, origin, force);
    wrong = problems(daemon, merged);
    if (!wrong.empty()) return refused(wrong);
    return Result<ConfigDocument>::good(std::move(merged));
}

/// @brief Merge values by origin rules and persist.
/// @param daemon Target daemon.
/// @param yaml_text Incoming YAML.
/// @param origin Claimed origin of the values.
/// @param force Overwrite protected local keys when true.
/// @return Rejected paths and error text.
ConfigService::SetResult ConfigService::set(const std::string& daemon, const std::string& yaml_text, Origin origin, bool force)
{
    std::lock_guard<std::mutex> lk(write_mu_);
    auto current = pst_.load_config(daemon);
    const ConfigDocument* before = current.ok() ? &*current : nullptr;
    SetResult res;
    std::vector<std::string> rejected;
    auto merged = merge(daemon, yaml_text, origin, force, before, &rejected);
    if (merged.ok())
    {
        res = save(daemon, before, *merged, origin, [&] { return pst_.save_config(daemon, *merged); });
    }
    else { res.error = merged.error.code == Errc::InvalidArgument ? merged.error.message : merged.error.str(); }
    res.rejected = std::move(rejected);
    return res;
}

/// @copydoc push
ConfigService::PushResult ConfigService::push(const std::map<std::string, std::string>& documents, const std::function<Error(const std::map<std::string, ConfigDocument>&)>& store)
{
    using Outcome = PushResult::Outcome;
    PushResult res;
    std::lock_guard<std::mutex> lk(write_mu_);
    const auto end = [&](Outcome o, const std::string& why) {
        res.outcome = o;
        res.error = why;
        return res;
    };
    if (!pending_.id.empty() && documents.count(guarded_)) return end(Outcome::Later, "a network change is waiting for its confirmation");
    std::map<std::string, ConfigDocument> merged;
    std::optional<ConfigDocument> network_before;
    for (const auto& kv : documents)
    {
        auto current = pst_.load_config(kv.first);
        std::vector<std::string> kept;
        auto doc = merge(kv.first, kv.second, Origin::Hq, false, current.ok() ? &*current : nullptr, &kept);
        if (!doc.ok()) return end(Outcome::Invalid, kv.first + ": " + doc.error.message);
        for (const auto& path : kept) res.kept.push_back(kv.first + "." + path);
        if (kv.first == guarded_ && current.ok()) network_before = *current;
        merged[kv.first] = std::move(*doc);
    }
    if (merged.empty()) return res;
    const auto store_all = [&] { return store(merged); };
    auto network = merged.find(guarded_);
    if (network == merged.end())
    {
        const Error e = store_all();
        return e.ok() ? res : end(Outcome::Later, e.str());
    }
    const SetResult saved = save(guarded_, network_before ? &*network_before : nullptr, network->second, Origin::Hq, store_all);
    if (!saved.ok) return end(Outcome::Later, saved.error);
    res.change_id = saved.change_id;
    return res;
}

} // namespace istate
} // namespace instr
