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
 * @file daemons/istate/src/orchestrator.cpp
 * @brief istate orchestration implementation (REQ §7.1): startup order, spoke liveness, systemd start/stop requests, and spoke state tracking exposed northbound.
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include "instr/istate/orchestrator.h"

#include "instr/alarms_gen.h"

#include <algorithm>

#include "instr/transport/transport.h"

namespace instr
{
/// @brief istate: /pst owner, spoke orchestrator and HQ northbound bridge (R4, §7.1).
namespace istate
{

/// @brief Canonical name of a spoke state.
/// @param s State to name.
/// @return Canonical lowercase name.
const char* spoke_state_name(SpokeState s)
{
    switch (s)
    {
    case SpokeState::Expected: return "expected";
    case SpokeState::Starting: return "starting";
    case SpokeState::Ready: return "ready";
    case SpokeState::Degraded: return "degraded";
    case SpokeState::Stopped: return "stopped";
    case SpokeState::Hung: return "hung";
    }
    return "unknown";
}

/// @brief Startup order (§7.1).
/// @return The declared startup order.
const std::vector<std::string>& startup_order()
{
    static const std::vector<std::string> order = {
        "faults", "monitord", "hardware", "alarms", "logmanager", "telemetry", "networkd", "ota", "backup",
    };
    return order;
}

/// @brief Dependency edges between daemons.
/// @return The dependency edges.
const std::map<std::string, std::vector<std::string>>& dependency_edges()
{
    static const std::map<std::string, std::vector<std::string>> edges = {
        {"faults", {}}, {"monitord", {}}, {"hardware", {}}, {"alarms", {}}, {"logmanager", {}}, {"telemetry", {"faults", "monitord", "hardware"}}, {"networkd", {"faults", "monitord", "hardware", "alarms", "logmanager", "telemetry"}}, {"ota", {"networkd"}}, {"backup", {"networkd"}},
    };
    return edges;
}

/// @brief Tell the event sink. Call without mu_: the sink writes to the disk.
/// @param kind Event kind.
/// @param detail Its detail.
void Orchestrator::report(const std::string& kind, const std::string& detail)
{
    std::function<void(const std::string&, const std::string&)> sink;
    {
        std::lock_guard<std::recursive_mutex> lk(mu_);
        sink = event_sink_;
    }
    if (sink) sink(kind, detail);
}

/// @brief Declare all spokes in startup order.
/// @param names Spoke names to declare.
void Orchestrator::declare_spokes(const std::vector<std::string>& names)
{
    std::lock_guard<std::recursive_mutex> lk(mu_);
    for (const auto& n : names)
    {
        SpokeInfo info;
        info.name = n;
        info.unit = "instr-" + n + ".service";
        spokes_[n] = info;
    }
}

/// @brief Start units in dependency order.
/// @return True when every required unit started.
bool Orchestrator::start_all()
{
    bool ok = true;
    // Readiness order = startup_order with dependency edges respected (edges
    // are consistent with the declared order).
    for (const auto& name : startup_order())
    {
        std::string unit;
        {
            std::lock_guard<std::recursive_mutex> lk(mu_);
            auto it = spokes_.find(name);
            if (it == spokes_.end()) continue;
            unit = it->second.unit;
            it->second.state = SpokeState::Starting;
        }
        // Dependencies start earlier in the declared order (systemd owns unit
        // ordering); readiness arrives via registration.
        const bool started = plat_.unit_start(unit).ok();
        if (!started)
        {
            std::lock_guard<std::recursive_mutex> lk(mu_);
            SpokeInfo& info = spokes_[name];
            if (info.state == SpokeState::Starting) info.state = SpokeState::Degraded; // else it is here all the same
            ok = false;
        }
        report("restart", "{\"daemon\":\"" + name + "\",\"action\":\"" + (started ? "start" : "start-failed") + "\"}");
    }
    return ok;
}

/// @brief Process a registration handshake.
/// @param name Spoke registering.
/// @param build_version Reported build.
/// @param proto_version Reported proto version.
/// @param capabilities Reported capabilities.
/// @param refusal_reason Receives the refusal reason.
/// @return The handshake outcome.
Orchestrator::Reg Orchestrator::register_spoke(const std::string& name, const std::string& build_version, uint32_t proto_version, const std::vector<std::string>& capabilities, std::string* refusal_reason)
{
    std::unique_lock<std::recursive_mutex> lk(mu_);
    auto it = spokes_.find(name);
    if (it == spokes_.end())
    {
        if (refusal_reason) *refusal_reason = "unknown daemon: " + name;
        return Reg::NameMismatch;
    }
    if (proto_version != transport::kProtoSchemaVersion)
    {
        // Proto version mismatch: refuse registration, raise an alarm, never
        // guess (REQ §3.1, §11).
        if (refusal_reason) *refusal_reason = "proto schema version mismatch: spoke " + std::to_string(proto_version) + " vs istate " + std::to_string(transport::kProtoSchemaVersion);
        it->second.state = SpokeState::Degraded;
        lk.unlock();
        // Use the generated id, not a literal: a hand-written one had the
        // module and type nibbles transposed (0x1_01_0_3001 instead of
        // 0x1_01_3_0001), so HQ would have received an alarm that decodes to
        // nothing in the catalog (§8).
        report("alarm", "{\"alarm_id\":" + std::to_string(INSTR_ALARM_ISTATE_PROTO_MISMATCH) + ",\"detail\":\"proto mismatch " + name + "\"}");
        return Reg::SchemaMismatch;
    }
    it->second.build_version = build_version;
    it->second.proto_version = proto_version;
    it->second.capabilities = capabilities;
    it->second.state = SpokeState::Starting;
    it->second.last_seen_mono = ts_.mono_ns();
    return Reg::Accepted;
}

/// @brief Mark a spoke ready.
/// @param name Spoke that became ready.
void Orchestrator::mark_ready(const std::string& name)
{
    std::lock_guard<std::recursive_mutex> lk(mu_);
    auto it = spokes_.find(name);
    if (it == spokes_.end()) return;
    it->second.state = SpokeState::Ready;
    it->second.live = true;
    it->second.last_seen_mono = ts_.mono_ns();
}

/// @brief Record inbound activity from a spoke.
/// @param name Spoke that sent data.
void Orchestrator::note_spoke_activity(const std::string& name)
{
    std::lock_guard<std::recursive_mutex> lk(mu_);
    auto it = spokes_.find(name);
    if (it == spokes_.end()) return;
    it->second.last_seen_mono = ts_.mono_ns();
    it->second.live = true;
    if (it->second.state == SpokeState::Starting || it->second.state == SpokeState::Degraded || it->second.state == SpokeState::Hung) it->second.state = SpokeState::Ready;
}

/// @brief Mark a spoke stopped.
/// @param name Spoke that stopped.
void Orchestrator::mark_stopped(const std::string& name)
{
    std::lock_guard<std::recursive_mutex> lk(mu_);
    auto it = spokes_.find(name);
    if (it == spokes_.end()) return;
    it->second.state = SpokeState::Stopped;
    it->second.live = false;
}

/// @brief Record a pong answering an outstanding ping.
/// @param daemon Spoke that answered.
/// @param nonce Ping nonce answered.
void Orchestrator::note_pong(const std::string& daemon, uint64_t nonce)
{
    std::lock_guard<std::recursive_mutex> lk(mu_);
    auto it = spokes_.find(daemon);
    if (it == spokes_.end()) return;
    SpokeInfo& info = it->second;
    // A stale nonce (an answer to a ping we already gave up on) still proves
    // the spoke is alive, so accept it rather than insisting on the latest.
    (void)nonce;
    info.last_pong_mono = ts_.mono_ns();
    info.last_seen_mono = info.last_pong_mono;
    ++info.pongs_received;
    info.live = true;
    if (info.state == SpokeState::Hung) info.state = SpokeState::Ready;
}

/// @brief Sweep spokes for hangs; emit events and request restarts.
/// @param now_s Current monotonic seconds.
/// @param hang_timeout_s Silence threshold in seconds.
/// @return Liveness events to emit.
std::vector<Orchestrator::LivenessEvent> Orchestrator::liveness_sweep(double now_s, double hang_timeout_s)
{
    std::vector<LivenessEvent> out;
    std::vector<std::pair<std::string, std::string>> hung; // daemon and unit
    std::unique_lock<std::recursive_mutex> lk(mu_);
    const uint64_t now_mono = ts_.mono_ns();
    for (auto& kv : spokes_)
    {
        SpokeInfo& info = kv.second;
        if (info.state == SpokeState::Stopped || info.state == SpokeState::Expected) continue;

        // Send this round's ping. A spoke with no open session cannot be pinged.
        bool pinged = false;
        if (send_ping_)
        {
            info.ping_nonce = ++next_nonce_;
            pinged = send_ping_(kv.first, info.ping_nonce);
            if (pinged)
            {
                info.last_ping_mono = now_mono;
                ++info.pings_sent;
            }
        }

        // An explicit probe overrides the channel signal where one is wired.
        auto pit = probes_.find(kv.first);
        bool alive;
        if (pit != probes_.end()) { alive = pit->second(); }
        else if (send_ping_ && !pinged)
        {
            // Not attached: crashed, or not up yet. That is not a hang (systemd
            // restarts what exits), but it is not alive either.
            info.live = false;
            if (info.state == SpokeState::Ready)
            {
                info.state = SpokeState::Degraded;
                out.push_back({kv.first, "degraded"});
            }
            continue;
        }
        else if (!send_ping_)
        {
            // No liveness mechanism available: do not invent a hang.
            alive = true;
        }
        else
        {
            // Silence is measured from the last thing the spoke actually said —
            // a pong or real traffic — never reset by our own sweep.
            const uint64_t last = std::max(info.last_pong_mono, info.last_seen_mono);
            const double silent_s = last == 0 ? 0.0 : double(now_mono - last) / 1e9;
            // Give a freshly registered spoke one full timeout to answer.
            alive = last == 0 ? (double(now_mono - info.last_ping_mono) / 1e9 < hang_timeout_s) : (silent_s < hang_timeout_s);
        }

        if (!alive)
        {
            if (info.state != SpokeState::Hung)
            {
                // A process that is running but not responding must not look healthy.
                info.state = SpokeState::Hung;
                info.live = false;
                out.push_back({kv.first, "hung"});
                // Request restart through systemd (§7.1: orchestration, not
                // supervision — systemd owns the restart itself).
                hung.emplace_back(kv.first, info.unit);
                out.push_back({kv.first, "restarted"});
            }
        }
        else if (info.state == SpokeState::Hung)
        {
            info.state = SpokeState::Ready;
            info.live = true;
            out.push_back({kv.first, "recovered"});
        }
        else { info.live = true; }
        (void)now_s;
    }
    lk.unlock(); // systemctl and the event wait for the disk
    for (const auto& h : hung)
    {
        (void)plat_.unit_restart(h.second);
        report("restart", "{\"daemon\":\"" + h.first + "\",\"reason\":\"hang\"}");
    }
    return out;
}

/// @brief True while every required daemon is attached and answering.
///
/// A daemon an operator stopped on purpose does not count as down.
/// @return False when a required daemon is missing, disconnected or hung.
bool Orchestrator::required_live() const
{
    std::lock_guard<std::recursive_mutex> lk(mu_);
    for (const auto& name : required_)
    {
        auto it = spokes_.find(name);
        if (it == spokes_.end() || it->second.state == SpokeState::Stopped) continue;
        if (it->second.state != SpokeState::Ready || !it->second.live) return false;
    }
    return true;
}

/// @brief Start, stop or restart a spoke's unit on request.
/// @param name Spoke to control.
/// @param action "start", "stop" or "restart".
/// @return ok() once systemd accepted the request, or why it was refused.
Error Orchestrator::control(const std::string& name, const std::string& action)
{
    std::lock_guard<std::mutex> one(control_mu_);
    if (action != "start" && action != "stop" && action != "restart") return Error::make(Errc::InvalidArgument, "action must be start|stop|restart", action);
    std::string unit;
    SpokeState before, during;
    bool live;
    {
        // Noted first: a sweep in between must not take the daemon that goes
        // away for one that crashed.
        std::lock_guard<std::recursive_mutex> lk(mu_);
        auto it = spokes_.find(name);
        if (it == spokes_.end()) return Error::make(Errc::NotFound, "unknown spoke", name);
        SpokeInfo& info = it->second;
        unit = info.unit;
        before = info.state;
        live = info.live;
        if (action == "stop")
        {
            info.state = SpokeState::Stopped;
            info.live = false;
        }
        else if (action == "restart" || info.state == SpokeState::Stopped || info.state == SpokeState::Expected) { info.state = SpokeState::Starting; }
        during = info.state;
    }
    // systemctl is a program on the disk: nobody waits for it with mu_ held.
    const Error e = action == "start" ? plat_.unit_start(unit) : action == "stop" ? plat_.unit_stop(unit) : plat_.unit_restart(unit);
    if (e.ok()) return e;
    std::lock_guard<std::recursive_mutex> lk(mu_);
    SpokeInfo& info = spokes_[name];
    if (info.state == during)
    {
        info.state = before;
        info.live = live;
    }
    return e;
}

/// @brief Look up one spoke.
/// @param name Spoke to look up.
/// @return A copy of the info as it is now, or NotFound.
Result<std::shared_ptr<const SpokeInfo>> Orchestrator::spoke(const std::string& name) const
{
    using R = Result<std::shared_ptr<const SpokeInfo>>;
    std::lock_guard<std::recursive_mutex> lk(mu_);
    auto it = spokes_.find(name);
    if (it == spokes_.end()) return R::fail(Errc::NotFound, "unknown spoke", name);
    return R::good(std::make_shared<const SpokeInfo>(it->second));
}

/// @brief True when every declared spoke is Ready.
/// @return True when every declared spoke is Ready.
bool Orchestrator::all_ready() const
{
    std::lock_guard<std::recursive_mutex> lk(mu_);
    for (const auto& kv : spokes_)
        if (kv.second.state != SpokeState::Ready) return false;
    return !spokes_.empty();
}

/// @brief True when any spoke is Degraded or Hung.
/// @return True when any spoke is Degraded or Hung.
bool Orchestrator::degraded() const
{
    std::lock_guard<std::recursive_mutex> lk(mu_);
    for (const auto& kv : spokes_)
        if (kv.second.state == SpokeState::Degraded || kv.second.state == SpokeState::Hung || kv.second.state == SpokeState::Stopped) return true;
    return false;
}

/// @brief Names of the spokes that make degraded() true.
/// @return The names.
std::vector<std::string> Orchestrator::degraded_units() const
{
    std::lock_guard<std::recursive_mutex> lk(mu_);
    std::vector<std::string> out;
    for (const auto& kv : spokes_)
        if (kv.second.state == SpokeState::Degraded || kv.second.state == SpokeState::Hung || kv.second.state == SpokeState::Stopped) out.push_back(kv.first);
    return out;
}

/// @copydoc connected
bool Orchestrator::connected(const std::string& daemon) const
{
    std::lock_guard<std::recursive_mutex> lk(mu_);
    auto it = spokes_.find(daemon);
    return it != spokes_.end() && (it->second.state == SpokeState::Ready || it->second.state == SpokeState::Degraded);
}

/// @brief Render the fleet status as JSON.
/// @return The fleet status as JSON.
std::string Orchestrator::status_json() const
{
    std::lock_guard<std::recursive_mutex> lk(mu_);
    JValue arr = JValue::array();
    for (const auto& kv : spokes_)
    {
        JValue o = JValue::object();
        o.set("name", JValue(kv.second.name));
        o.set("state", JValue(spoke_state_name(kv.second.state)));
        o.set("live", JValue(kv.second.live));
        o.set("build_version", JValue(kv.second.build_version));
        o.set("proto_version", JValue(double(kv.second.proto_version)));
        JValue caps = JValue::array();
        for (const auto& c : kv.second.capabilities) caps.push(JValue(c));
        o.set("capabilities", caps);
        arr.push(o);
    }
    return arr.dump();
}

} // namespace istate
} // namespace instr