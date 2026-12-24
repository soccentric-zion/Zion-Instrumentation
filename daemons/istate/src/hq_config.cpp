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
 * @file daemons/istate/src/hq_config.cpp
 * @brief Configuration pushed by HQ: verified, applied all or nothing, and reported.
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include "instr/istate/hq_config.h"

#include "instr/common/crypto.h"
#include "instr/common/signature.h"
#include "instr/istate/core.h"

namespace instr
{
/// @brief istate: /pst owner, spoke orchestrator and HQ northbound bridge (R4, §7.1).
namespace istate
{
namespace agent = zionhq::agent;

/// @copydoc HqConfig::HqConfig
HqConfig::HqConfig(IstateCore& core, std::function<Trust()> trust, std::function<Error(uint64_t)> set_revision) : core_(core), trust_(std::move(trust)), set_revision_(std::move(set_revision))
{
    load();
    // After a system reset the record is gone, and so is what HQ had applied:
    // from revision 0 on HQ sends it again.
    if (last_.report.revision() == 0 && trust_().revision != 0) (void)set_revision_(0);
}

/// @brief Where the record is kept.
/// @return The path.
std::string HqConfig::path() const
{
    return core_.options().pst_root + "/state/istate/hq-config.json";
}

/// @brief Read the record; without one there is nothing on trial.
void HqConfig::load()
{
    auto text = AtomicFile::read_protected(core_.filesystem(), path());
    if (!text.ok()) return;
    auto j = json_parse(*text);
    auto raw = j.ok() ? crypto::base64_decode(j->get_string("report")) : Result<std::string>::fail(j.error);
    if (!raw.ok() || !last_.report.ParseFromString(*raw)) return last_.report.Clear();
    last_.change_id = j->get_string("change_id");
}

/// @brief Store the record.
/// @return ok(), or the storage error.
Error HqConfig::save()
{
    JValue j = JValue::object();
    j.set("report", JValue(crypto::base64_encode(last_.report.SerializeAsString())));
    j.set("change_id", JValue(last_.change_id));
    core_.filesystem().mkdirs(core_.options().pst_root + "/state/istate");
    return AtomicFile::write_protected(core_.filesystem(), path(), j.dump());
}

/// @brief Store a report for delivery.
/// @param report The report.
/// @return True once stored.
bool HqConfig::send(const agent::ConfigReport& report)
{
    agent::AgentFrame f;
    *f.mutable_config_report() = report;
    return core_.outbox().report(f);
}

/// @copydoc receive
void HqConfig::receive(const agent::ConfigPush& push)
{
    std::lock_guard<std::mutex> lk(mu_);
    const Trust trust = trust_();
    agent::ConfigPayload payload;
    const bool parsed = payload.ParseFromString(push.payload());
    agent::ConfigReport report;
    report.set_revision(payload.revision()); // only tells HQ which push this was
    const auto refuse = [&](agent::ConfigReport::Result result, const std::string& why) {
        report.set_result(result);
        report.set_error(why);
        core_.log().error("istate", "refused a configuration from HQ: " + why);
        send(report);
    };

    const Error sig = crypto::verify_ed25519(trust.signing_key, push.payload(), push.signature());
    if (!sig.ok()) return refuse(agent::ConfigReport::REJECTED_SIGNATURE, trust.signing_key.empty() ? "no signing key was given at pairing" : "the signature is not HQ's");
    if (!parsed) return refuse(agent::ConfigReport::REJECTED_INVALID, "the payload is unreadable");
    if (trust.device_id.empty() || payload.device_id() != trust.device_id) return refuse(agent::ConfigReport::REJECTED_INVALID, "it is meant for another device");
    if (payload.revision() == last_.report.revision() && payload.revision() != 0)
    {
        // HQ has not heard yet: on trial the answer follows, otherwise once more.
        tick_locked();
        if (last_.change_id.empty() && payload.revision() == trust.revision) send(last_.report);
        if (!last_.change_id.empty() || payload.revision() == trust.revision) return;
    }
    if (payload.revision() <= trust.revision) return refuse(agent::ConfigReport::REJECTED_INVALID, "revision " + std::to_string(trust.revision) + " is already in force");

    std::map<std::string, std::string> docs(payload.daemon_yaml().begin(), payload.daemon_yaml().end());
    const ConfigService::PushResult r = core_.push_config(docs);
    using Outcome = ConfigService::PushResult::Outcome;
    if (r.outcome == Outcome::Invalid) return refuse(agent::ConfigReport::REJECTED_INVALID, r.error);
    if (r.outcome == Outcome::Later)
    {
        core_.log().warning("istate", "configuration revision " + std::to_string(payload.revision()) + " from HQ is not applied yet: " + r.error);
        return;
    }
    for (const auto& p : r.kept) report.add_kept_local_paths(p);
    report.set_result(r.kept.empty() ? agent::ConfigReport::APPLIED : agent::ConfigReport::PARTIAL);
    last_.report = report;
    last_.change_id = r.change_id;
    core_.log().info("istate", "configuration revision " + std::to_string(payload.revision()) + " from HQ applied" + (r.change_id.empty() ? "" : "; its network settings are on trial"));
    if (last_.change_id.empty())
    {
        // The revision last: until it is stored, HQ sending the push again is harmless.
        const Error e = save();
        if (!e.ok()) core_.log().error("istate", "cannot record HQ's configuration: " + e.str());
        if (send(last_.report)) (void)set_revision_(payload.revision());
        return;
    }
    const Error e = save();
    if (!e.ok()) core_.log().error("istate", "cannot record HQ's configuration: " + e.str());
}

/// @copydoc tick
void HqConfig::tick()
{
    std::lock_guard<std::mutex> lk(mu_);
    tick_locked();
}

/// @brief See tick().
void HqConfig::tick_locked()
{
    if (last_.change_id.empty()) return;
    const ConfigService::ChangeState s = core_.config_service().change_state(last_.change_id);
    if (s.waiting)
    {
        // A further change joined it; they stand or fall together.
        if (s.change_id != last_.change_id)
        {
            last_.change_id = s.change_id;
            (void)save();
        }
        return;
    }
    if (s.undone)
    {
        last_.report.set_result(agent::ConfigReport::ROLLED_BACK);
        last_.report.set_error("the network settings were undone: " + s.reason);
    }
    if (!send(last_.report)) return; // tried again at the next tick
    last_.change_id.clear();
    (void)save();
    (void)set_revision_(last_.report.revision());
}

/// @copydoc reset
void HqConfig::reset()
{
    std::lock_guard<std::mutex> lk(mu_);
    last_ = Record{};
    core_.filesystem().remove(path(), false);
    (void)set_revision_(0);
}

} // namespace istate
} // namespace instr
