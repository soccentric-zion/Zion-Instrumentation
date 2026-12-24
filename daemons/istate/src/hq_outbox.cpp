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
 * @file daemons/istate/src/hq_outbox.cpp
 * @brief Turns what the daemons report into AgentLink frames and keeps them in the HQ spool.
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include "instr/istate/hq_outbox.h"

#include <algorithm>
#include <cmath>

#include "instr/alarms_gen.h"
#include "instr/common/json.h"

namespace instr
{
/// @brief istate: /pst owner, spoke orchestrator and HQ northbound bridge (R4, §7.1).
namespace istate
{

namespace agent = zionhq::agent;

namespace
{

constexpr int kSamplesPerFrame = 500;          ///< Keeps a frame far below HQ's 4 MiB limit.
constexpr size_t kMaxDetail = 64 * 1024;       ///< Longer event details are left out.
constexpr size_t kMaxText = 8 * 1024;          ///< Longer messages are cut.
constexpr int64_t kClockStepNs = 1'000'000'000; ///< Smaller differences are drift, not a clock that was set.

/// @brief X.733 name of a common.Severity value.
const char* severity_name(int severity)
{
    switch (severity)
    {
    case 4: return "critical";
    case 3: return "major";
    case 2: return "minor";
    case 1: return "warning";
    default: return "indeterminate";
    }
}

/// @brief Catalog entry of an alarm; nullptr for one an application declared at run time.
const AlarmCatalogEntry* catalog_entry(uint32_t id)
{
    for (const auto& e : INSTR_ALARM_CATALOG)
        if (e.id == id) return &e;
    return nullptr;
}

/// @brief Clean, bounded text.
std::string text(const std::string& s)
{
    return utf8_clean(s.size() > kMaxText ? s.substr(0, kMaxText) : s);
}

/// @brief Move every time in a frame by @p ms.
void shift_times(agent::AgentFrame* f, int64_t ms)
{
    const auto move = [ms](int64_t t) { return t ? t + ms : 0; };
    if (f->has_telemetry_batch())
        for (auto& s : *f->mutable_telemetry_batch()->mutable_samples()) s.set_recorded_at_unix_ms(move(s.recorded_at_unix_ms()));
    else if (f->has_event_batch())
        for (auto& e : *f->mutable_event_batch()->mutable_events()) e.set_at_unix_ms(move(e.at_unix_ms()));
    else if (f->has_fault_event())
        f->mutable_fault_event()->set_at_unix_ms(move(f->fault_event().at_unix_ms()));
    else if (f->has_alarm_event())
        f->mutable_alarm_event()->set_at_unix_ms(move(f->alarm_event().at_unix_ms()));
}

} // namespace

/// @brief Copy of @p s in which every byte that is not valid UTF-8 is replaced.
/// @param s Any bytes.
/// @return Valid UTF-8.
std::string utf8_clean(const std::string& s)
{
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();)
    {
        const auto c = static_cast<unsigned char>(s[i]);
        const size_t n = c < 0x80 ? 1 : c >= 0xC2 && c < 0xE0 ? 2 : c >= 0xE0 && c < 0xF0 ? 3 : c >= 0xF0 && c < 0xF5 ? 4 : 0;
        bool ok = n && i + n <= s.size();
        for (size_t k = 1; ok && k < n; ++k) ok = (static_cast<unsigned char>(s[i + k]) & 0xC0) == 0x80;
        if (ok && n > 2)
        {
            const auto d = static_cast<unsigned char>(s[i + 1]);
            // Overlong forms, surrogates and values past U+10FFFF.
            ok = !(c == 0xE0 && d < 0xA0) && !(c == 0xED && d > 0x9F) && !(c == 0xF0 && d < 0x90) && !(c == 0xF4 && d > 0x8F);
        }
        if (ok) { out.append(s, i, n); }
        else { out += "\xEF\xBF\xBD"; }
        i += ok ? n : 1;
    }
    return out;
}

/// @brief Bind the outbox.
/// @param fs Storage backend.
/// @param ts Clock.
/// @param log Logger.
/// @param cfg Where the spool is and how large it may get.
HqOutbox::HqOutbox(IFileSystem& fs, TimeSource& ts, Logger& log, HqSpoolConfig cfg) : ts_(ts), log_(log), cfg_(cfg), spool_(fs, std::move(cfg))
{
}

/// @brief Open the spool.
/// @return ok(), or the storage error.
Error HqOutbox::open()
{
    HqSpool::OpenReport rep;
    Error e = spool_.open(&rep);
    if (!e.ok())
    {
        log_.critical("istate", "HQ spool cannot be opened, nothing will be kept for HQ: " + e.str());
        return e;
    }
    if (rep.damaged_bytes) log_.warning("istate", "HQ spool: skipped " + std::to_string(rep.damaged_bytes) + " damaged bytes");
    if (rep.renumbered) log_.warning("istate", "HQ spool: state file lost, frames renumbered under a new epoch");
    std::lock_guard<std::mutex> lk(mu_);
    open_ = true;
    return e;
}

/// @brief Keep telemetry (paired) or not.
/// @param paired Whether the device is paired.
void HqOutbox::set_paired(bool paired)
{
    std::lock_guard<std::mutex> lk(mu_);
    paired_ = paired;
}

/// @brief Called after each stored frame.
/// @param f Callback; must not block.
void HqOutbox::set_wake(std::function<void()> f)
{
    std::lock_guard<std::mutex> lk(mu_);
    wake_ = std::move(f);
}

/// @brief Called when protected frames start or stop being lost.
/// @param f Callback.
void HqOutbox::set_on_overflow(std::function<void(bool, uint64_t)> f)
{
    std::lock_guard<std::mutex> lk(mu_);
    on_overflow_ = std::move(f);
}

/// @brief Where the names of degraded units in a health report come from.
/// @param f Returns the names.
void HqOutbox::set_degraded_units(std::function<std::vector<std::string>()> f)
{
    std::lock_guard<std::mutex> lk(mu_);
    degraded_units_ = std::move(f);
}

/// @brief Wall time of a monotonic time of this boot.
int64_t HqOutbox::unix_ms(uint64_t mono_ns)
{
    const uint64_t now = ts_.mono_ns();
    const uint64_t age = mono_ns && mono_ns < now ? now - mono_ns : 0;
    return (ts_.wall_ns() - int64_t(age)) / 1'000'000;
}

/// @brief Put one frame on disk.
/// @param cls Its class.
/// @param frame The frame.
/// @return True once it is stored.
bool HqOutbox::store(SpoolClass cls, const agent::AgentFrame& frame)
{
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!open_) return false;
    }
    Stamp at;
    at.mono_ns = ts_.mono_ns();
    at.wall_ns = ts_.wall_ns();
    at.boot_id = ts_.boot_id();
    auto r = spool_.append(cls, frame.SerializeAsString(), at);
    std::function<void()> wake;
    {
        std::lock_guard<std::mutex> lk(mu_);
        // Telemetry refused by a spool full of faults is counted there.
        const bool failed = !r.ok() && r.error.code != Errc::BudgetExceeded;
        if (failed && !failing_) log_.error("istate", "HQ spool: cannot store a frame: " + r.error.str());
        failing_ = failed;
        wake = wake_;
    }
    if (!r.ok()) return false;
    if (r->lost_protected) note_loss(r->lost_protected);
    if (wake) wake();
    return true;
}

/// @brief Protected frames were dropped to make room.
/// @param lost How many.
void HqOutbox::note_loss(uint64_t lost)
{
    std::function<void(bool, uint64_t)> cb;
    {
        std::lock_guard<std::mutex> lk(mu_);
        lost_ += lost;
        if (losing_) return;
        losing_ = true;
        cb = on_overflow_;
        lost = lost_;
    }
    log_.critical("istate", "HQ spool is full of faults, alarms and events: the oldest are being lost");
    JValue d = JValue::object();
    d.set("spool_overflow", JValue(true));
    event("spool", "istate", d.dump());
    if (cb) cb(true, lost);
}

/// @brief A telemetry batch.
/// @param payload_json {"samples":[…],"health":{…}}.
void HqOutbox::telemetry(const std::string& payload_json)
{
    auto j = json_parse(payload_json);
    if (!j.ok()) return;
    bool paired;
    {
        std::lock_guard<std::mutex> lk(mu_);
        paired = paired_;
        if (const JValue* h = j->find("health"); h && h->is_object())
        {
            agent::HealthReport rep;
            rep.set_score(h->get_number("score"));
            rep.set_at_unix_ms(unix_ms(uint64_t(j->get_number("mono_ns"))));
            if (const JValue* f = h->find("factors"); f && f->is_object())
                for (const auto& kv : f->members()) (*rep.mutable_factors())[utf8_clean(kv.first)] = kv.second.as_number();
            if (degraded_units_)
                for (const auto& u : degraded_units_()) rep.add_degraded_units(utf8_clean(u));
            if (std::isfinite(rep.score())) health_ = std::move(rep);
        }
    }
    const JValue* samples = j->find("samples");
    if (!paired || !samples || !samples->is_array()) return;
    agent::AgentFrame frame;
    for (const auto& s : samples->items())
    {
        const JValue* value = s.find("value");
        if (!value || !value->is_number() || !std::isfinite(value->as_number())) continue;
        auto* out = frame.mutable_telemetry_batch()->add_samples();
        out->set_metric(text(s.get_string("metric")));
        out->set_value(value->as_number());
        out->set_recorded_at_unix_ms(unix_ms(uint64_t(s.get_number("mono_ns"))));
        if (const JValue* tags = s.find("tags"); tags && tags->is_object())
            for (const auto& kv : tags->members()) (*out->mutable_tags())[utf8_clean(kv.first)] = text(kv.second.as_string());
        if (frame.telemetry_batch().samples_size() < kSamplesPerFrame) continue;
        store(SpoolClass::Telemetry, frame);
        frame.Clear();
    }
    if (frame.telemetry_batch().samples_size()) store(SpoolClass::Telemetry, frame);
}

/// @brief A hardware check result, sent as the metric hardware.health.
/// @param payload_json The result.
/// @param mono_ns When it was taken; 0 = now.
void HqOutbox::hardware_health(const std::string& payload_json, uint64_t mono_ns)
{
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!paired_) return;
    }
    auto j = json_parse(payload_json);
    if (!j.ok()) return;
    static const char* const kStates[] = {"HEALTH_PASS", "HEALTH_DEGRADED", "HEALTH_FAIL", "HEALTH_NOT_PRESENT", "HEALTH_UNKNOWN"};
    const std::string state = j->get_string("state");
    int value = 4;
    for (int i = 0; i < 5; ++i)
        if (state == kStates[i]) value = i;
    agent::AgentFrame frame;
    auto* s = frame.mutable_telemetry_batch()->add_samples();
    s->set_metric("hardware.health");
    s->set_value(value);
    s->set_recorded_at_unix_ms(unix_ms(mono_ns));
    auto& tags = *s->mutable_tags();
    tags["device"] = text(j->get_string("device"));
    tags["check"] = text(j->get_string("check"));
    tags["state"] = text(state);
    store(SpoolClass::Telemetry, frame);
}

/// @brief A fault seen in the kernel log.
/// @param payload_json The fault.
/// @param mono_ns When it was seen; 0 = now.
void HqOutbox::fault(const std::string& payload_json, uint64_t mono_ns)
{
    auto j = json_parse(payload_json);
    if (!j.ok()) return;
    const int severity = int(j->get_number("severity"));
    agent::AgentFrame frame;
    auto* f = frame.mutable_fault_event();
    f->set_code(text(j->get_string("rule")));
    f->set_severity(severity >= 3 ? agent::FaultEvent::CRITICAL : severity >= 1 ? agent::FaultEvent::WARN : agent::FaultEvent::INFO);
    f->set_message(text(j->get_string("raw_line")));
    f->set_kind(agent::FaultEvent::RAISED);
    f->set_at_unix_ms(unix_ms(mono_ns));
    store(SpoolClass::Fault, frame);
}

/// @brief A change of an alarm.
/// @param payload_json The alarm event.
/// @param mono_ns When it happened; 0 = now.
void HqOutbox::alarm(const std::string& payload_json, uint64_t mono_ns)
{
    auto j = json_parse(payload_json);
    if (!j.ok()) return;
    const std::string action = j->get_string("action");
    if (action == "snapshot_request") return; // addressed to istate; the raise is its own event
    const auto id = uint32_t(j->get_number("alarm_id"));
    const AlarmCatalogEntry* entry = catalog_entry(id);
    if (entry && !entry->hq_reportable) return;
    agent::AgentFrame frame;
    auto* a = frame.mutable_alarm_event();
    a->set_alarm_id(id);
    a->set_name(entry ? entry->name : "");
    a->set_owner(text(j->get_string("owner")));
    a->set_active(action != "clear");
    a->set_severity(a->active() ? severity_name(int(j->get_number("severity"))) : "cleared");
    a->set_text(text(j->get_string("additional_text")));
    a->set_at_unix_ms(unix_ms(mono_ns));
    store(SpoolClass::Alarm, frame);
}

/// @brief A timeline event.
/// @param kind Event kind.
/// @param actor Who caused it.
/// @param detail_json Its details.
void HqOutbox::event(const std::string& kind, const std::string& actor, const std::string& detail_json)
{
    agent::AgentFrame frame;
    auto* e = frame.mutable_event_batch()->add_events();
    e->set_kind(text(kind));
    e->set_actor(text(actor));
    e->set_detail_json(detail_json.size() > kMaxDetail ? "{\"detail_omitted_bytes\":" + std::to_string(detail_json.size()) + "}" : utf8_clean(detail_json));
    e->set_at_unix_ms(unix_ms(0));
    store(SpoolClass::Event, frame);
}

/// @brief A command ack, config report or update progress.
/// @param frame The frame, without seq.
/// @return True once it is on disk.
bool HqOutbox::report(const agent::AgentFrame& frame)
{
    return store(SpoolClass::Report, frame);
}

/// @brief The latest device health not returned before.
/// @return The report.
std::optional<agent::HealthReport> HqOutbox::take_health()
{
    std::lock_guard<std::mutex> lk(mu_);
    std::optional<agent::HealthReport> out;
    out.swap(health_);
    return out;
}

/// @brief Stored frames after @p after_seq.
/// @param after_seq Last frame already sent on this connection.
/// @param max_records Most frames returned.
/// @param max_bytes Approximate limit on their size.
/// @return The frames, oldest first.
std::vector<HqOutbox::Outgoing> HqOutbox::read(uint64_t after_seq, size_t max_records, size_t max_bytes)
{
    const std::string epoch = spool_.epoch();
    const uint64_t boot = HqSpool::boot_tag(ts_.boot_id());
    const int64_t offset = ts_.wall_ns() - int64_t(ts_.mono_ns());
    std::vector<Outgoing> out;
    for (auto& e : spool_.read(after_seq, max_records, max_bytes))
    {
        Outgoing o;
        o.seq = e.seq;
        // The record's checksum was verified, so this cannot fail; an empty
        // frame would still be acked by HQ and removed.
        if (!o.frame.ParseFromString(e.payload)) o.frame.Clear();
        const int64_t moved = offset - (e.wall_ns - int64_t(e.mono_ns));
        if (e.boot == boot && std::abs(moved) > kClockStepNs) shift_times(&o.frame, moved / 1'000'000);
        o.frame.set_seq(e.seq);
        o.frame.set_spool_epoch(epoch);
        out.push_back(std::move(o));
    }
    return out;
}

/// @brief HQ stored everything up to @p up_to_seq.
/// @param epoch Spool epoch HQ named.
/// @param up_to_seq Last stored frame.
void HqOutbox::ack(const std::string& epoch, uint64_t up_to_seq)
{
    Error e = spool_.ack(epoch, up_to_seq);
    if (!e.ok()) log_.warning("istate", "HQ spool: ack ignored: " + e.str());
    std::function<void(bool, uint64_t)> cb;
    uint64_t lost = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!losing_ || spool_.bytes() > cfg_.max_bytes / 2) return;
        losing_ = false;
        lost = lost_;
        lost_ = 0;
        cb = on_overflow_;
    }
    JValue d = JValue::object();
    d.set("spool_overflow", JValue(false));
    d.set("frames_lost", JValue(double(lost)));
    event("spool", "istate", d.dump());
    if (cb) cb(false, lost);
}

/// @brief Forget everything.
/// @return ok(), or the storage error.
Error HqOutbox::reset()
{
    {
        std::lock_guard<std::mutex> lk(mu_);
        health_.reset();
        losing_ = false;
        lost_ = 0;
    }
    return spool_.reset();
}

/// @brief Save the acknowledged mark.
void HqOutbox::flush()
{
    Error e = spool_.flush();
    if (!e.ok()) log_.warning("istate", "HQ spool: cannot save the acknowledged mark: " + e.str());
}

} // namespace istate
} // namespace instr
