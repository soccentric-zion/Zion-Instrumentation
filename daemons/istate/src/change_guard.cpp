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
 * @file daemons/istate/src/change_guard.cpp
 * @brief Undoes a network change that nobody confirms (§7.2)
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include <algorithm>

#include "instr/common/crypto.h"
#include "instr/istate/config_service.h"

namespace instr
{
namespace istate
{

namespace
{
/// @brief Previous document, kept until the change is confirmed.
const char* const kJournal = "system/istate/pending-change.json";
constexpr uint64_t kSecond = 1'000'000'000ull;
} // namespace

/// @brief Store a merged document; one that can cut the connection waits for its confirmation.
/// @param daemon Target daemon.
/// @param before Document in force, null when there is none.
/// @param after Valid document to store.
/// @param origin Who set it.
/// @param store Writes the document.
/// @return The result, with a change id when it waits.
ConfigService::SetResult ConfigService::save(const std::string& daemon, const ConfigDocument* before, const ConfigDocument& after, Origin origin, const std::function<Error()>& store)
{
    SetResult res;
    Pending next = pending_;
    bool waits = false;
    if (clock_ && daemon == guarded_)
    {
        // A change on top of a pending one joins it: one confirmation covers
        // both, and undoing returns to the last document known to work.
        if (pending_.id.empty())
        {
            next = Pending{};
            next.yaml = before ? before->to_yaml() : "{}\n";
            next.origins = before ? before->origins_to_yaml() : "{}\n";
            next.hq_before = hq_online_ && hq_online_();
        }
        auto was = json_from_yaml_text(next.yaml), is = json_from_yaml_text(after.to_yaml());
        waits = was.ok() && is.ok() && cuts_(*was, *is);
    }
    if (waits)
    {
        std::string raw(8, '\0');
        Error e = crypto::random_bytes(reinterpret_cast<uint8_t*>(&raw[0]), raw.size());
        next.id = crypto::hex_encode(raw);
        next.by_operator = next.by_operator || (origin != Origin::Hq && origin != Origin::App);
        res.confirm_within_s = uint32_t(std::clamp<int64_t>(after.get_int("confirm_window_s", 60), 15, 600));
        next.deliver_at_ns = clock_->mono_ns() + kSecond;
        next.deadline_ns = next.deliver_at_ns + res.confirm_within_s * kSecond;
        next.revision = 0;
        next.applied = false;
        JValue j = JValue::object();
        j.set("change_id", JValue(next.id));
        j.set("yaml", JValue(next.yaml));
        j.set("origins", JValue(next.origins));
        // Before the new document: from here on a power cut leads back.
        if (e.ok()) e = pst_.write_protected(kJournal, j.dump());
        if (!e.ok())
        {
            res.error = "cannot prepare the way back, so nothing was changed: " + e.str();
            return res;
        }
        set_pending(next);
    }
    Error e = store();
    if (!e.ok())
    {
        res.error = e.str();
        res.confirm_within_s = 0;
        // Half of it may be written.
        if (waits) (void)undo("the new settings could not be stored");
        return res;
    }
    // Back to where it started: nothing left to confirm.
    if (!waits && clock_ && daemon == guarded_ && !pending_.id.empty()) (void)forget();
    if (waits) res.change_id = next.id;
    res.ok = true;
    return res;
}

/// @brief Change what the readers see of the pending change. Call with write_mu_ held.
/// @param next The change; an empty one when none waits.
void ConfigService::set_pending(const Pending& next)
{
    std::lock_guard<std::mutex> lk(mu_);
    pending_ = next;
}

/// @brief Remove the journal; the document in force stays.
/// @return ok(), or why it is still there.
Error ConfigService::forget()
{
    for (const std::string& p : {pst_.path(kJournal) + ".bak", pst_.path(kJournal)})
        if (fs_.exists(p))
        {
            Error e = fs_.remove(p, false);
            if (!e.ok()) return e;
        }
    set_pending(Pending{});
    return Error::none();
}

/// @brief Put the previous document back.
/// @param reason Why.
/// @return The event; empty when it could not be stored, then it is tried again.
ConfigService::ChangeEvent ConfigService::undo(const std::string& reason)
{
    auto doc = ConfigDocument::parse(pending_.yaml, JValue::object(), "previous settings");
    if (!doc.ok()) return {};
    (*doc).load_origins_yaml(pending_.origins);
    if (!pst_.save_config(guarded_, *doc).ok()) return {};
    ChangeEvent ev{pending_.id, "reverted", reason};
    {
        std::lock_guard<std::mutex> lk(mu_);
        undone_ = ev;
    }
    // If this fails the journal undoes the change once more, to the same document.
    if (!forget().ok()) set_pending(Pending{});
    return ev;
}

/// @copydoc guard_changes
std::string ConfigService::guard_changes(const std::string& daemon, CutsConnection cuts, TimeSource& clock, std::function<bool()> hq_online)
{
    std::lock_guard<std::mutex> lk(write_mu_);
    {
        std::lock_guard<std::mutex> seen(mu_);
        guarded_ = daemon;
        cuts_ = std::move(cuts);
        clock_ = &clock;
        hq_online_ = std::move(hq_online);
    }
    auto text = pst_.read_protected(kJournal);
    if (!text.ok()) return "";
    auto j = json_parse(*text);
    if (!j.ok()) return "";
    Pending left;
    left.id = (*j).get_string("change_id");
    left.yaml = (*j).get_string("yaml");
    left.origins = (*j).get_string("origins");
    set_pending(left);
    // Should it fail, the deadline of 0 has check_change() try again.
    return undo("").change_id;
}

/// @copydoc confirm_change
Error ConfigService::confirm_change(const std::string& change_id)
{
    std::lock_guard<std::mutex> lk(write_mu_);
    if (change_id.empty() || change_id != pending_.id) return Error::make(Errc::NotFound, "this change does not wait for a confirmation; it was undone, replaced or already confirmed", "confirm");
    if (clock_->mono_ns() >= pending_.deadline_ns) return Error::make(Errc::NotFound, "too late, this change is being undone", "confirm");
    if (!pending_.applied) return Error::make(Errc::Unavailable, "the change is not applied yet; try again", "confirm");
    return forget();
}

/// @copydoc revert_change
Result<ConfigService::ChangeEvent> ConfigService::revert_change(const std::string& change_id, const std::string& reason)
{
    std::lock_guard<std::mutex> lk(write_mu_);
    if (change_id.empty() || change_id != pending_.id) return Result<ChangeEvent>::fail(Errc::NotFound, "this change does not wait any more; it was undone, replaced or confirmed", "revert");
    ChangeEvent ev = undo(reason);
    if (ev.change_id.empty()) return Result<ChangeEvent>::fail(Errc::Io, "the previous settings could not be stored", "revert");
    return Result<ChangeEvent>::good(ev);
}

/// @copydoc pending_change
std::string ConfigService::pending_change() const
{
    std::lock_guard<std::mutex> lk(mu_);
    return pending_.id;
}

/// @copydoc for_delivery
ConfigService::Delivery ConfigService::for_delivery(const std::string& daemon) const
{
    std::lock_guard<std::mutex> lk(write_mu_);
    return {pst_.config(daemon), daemon == guarded_ ? pending_.id : ""};
}

/// @copydoc change_state
ConfigService::ChangeState ConfigService::change_state(const std::string& change_id) const
{
    std::lock_guard<std::mutex> lk(mu_);
    if (undone_.change_id == change_id) return {false, change_id, true, undone_.reason.empty() ? "the device restarted during the trial" : undone_.reason};
    return {!pending_.id.empty(), pending_.id, false, ""};
}

/// @copydoc trial
ConfigService::Trial ConfigService::trial() const
{
    std::lock_guard<std::mutex> lk(mu_);
    return {pending_.id, pending_.applied, undone_};
}

/// @copydoc change_delivered
void ConfigService::change_delivered(const std::string& change_id, uint64_t revision)
{
    std::lock_guard<std::mutex> lk(write_mu_);
    if (change_id != pending_.id) return;
    std::lock_guard<std::mutex> seen(mu_);
    pending_.revision = revision;
    pending_.applied = false;
}

/// @copydoc change_acked
ConfigService::ChangeEvent ConfigService::change_acked(uint64_t revision, bool applied, const std::string& reason)
{
    std::lock_guard<std::mutex> lk(write_mu_);
    if (pending_.id.empty() || pending_.revision == 0 || revision != pending_.revision) return {};
    {
        std::lock_guard<std::mutex> seen(mu_);
        pending_.applied = applied;
    }
    if (applied) return {};
    return undo("networkd could not apply it: " + reason);
}

/// @copydoc check_change
ConfigService::ChangeEvent ConfigService::check_change()
{
    std::lock_guard<std::mutex> lk(write_mu_);
    if (pending_.id.empty() || clock_->mono_ns() < pending_.deadline_ns) return {};
    if (!pending_.applied) return undo("it was not applied in time");
    if (pending_.by_operator) return undo("nobody confirmed it in time");
    // HQ and applications have nobody at the device. HQ being gone counts only
    // when it was there before: a device that works offline must stay
    // configurable.
    if (pending_.hq_before && !hq_online_()) return undo("HQ was reachable before the change and is not any more");
    ChangeEvent ev{pending_.id, "confirmed", pending_.hq_before ? "HQ is still reachable" : "HQ was not reachable before the change either"};
    if (!forget().ok()) return {};
    return ev;
}

/// @copydoc delivery_due
bool ConfigService::delivery_due() const
{
    std::lock_guard<std::mutex> lk(mu_);
    return !pending_.id.empty() && pending_.revision == 0 && clock_->mono_ns() >= pending_.deliver_at_ns;
}

/// @copydoc replace
ConfigService::SetResult ConfigService::replace(const std::map<std::string, ConfigDocument>& documents, const std::function<Error()>& store)
{
    SetResult res;
    std::lock_guard<std::mutex> lk(write_mu_);
    if (!pending_.id.empty())
    {
        res.error = "a network change is waiting for its confirmation; confirm it or let it expire first";
        return res;
    }
    for (const auto& kv : documents)
    {
        auto rules = validators_.find(kv.first);
        if (rules == validators_.end()) continue;
        auto j = json_from_yaml_text(kv.second.to_yaml());
        const auto problems = j.ok() ? rules->second(*j) : std::vector<std::string>{j.error.str()};
        if (problems.empty()) continue;
        res.error = "configuration rejected (" + kv.first + "):";
        for (const auto& p : problems) res.error += " " + p + ";";
        return res;
    }
    auto guarded = documents.find(guarded_);
    if (guarded != documents.end())
    {
        auto before = pst_.load_config(guarded_);
        return save(guarded_, before.ok() ? &*before : nullptr, guarded->second, Origin::Hq, store);
    }
    const Error e = store();
    res.ok = e.ok();
    if (!e.ok()) res.error = e.message;
    return res;
}

} // namespace istate
} // namespace instr
