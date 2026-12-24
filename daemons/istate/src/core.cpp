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
 * @file daemons/istate/src/core.cpp
 * @brief istate hub core implementation (REQ §7.1): composition of provisioning, configuration, orchestration, northbound paths, and the external interface (R2: the only process with an external interface).
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include "instr/istate/core.h"

#include "instr/networkd/settings.h"

#include "instr/alarms_gen.h"

#include <chrono>
#include <future>

#include "instr/common/version_gen.h"

namespace instr
{
/// @brief istate: /pst owner, spoke orchestrator and HQ northbound bridge (R4, §7.1).
namespace istate
{

/// @brief Construct the core and all subsystems.
IstateCore::IstateCore(IstateOptions opts, IFileSystem& fs, platform::IPlatform& plat, TimeSource& ts, Logger& log)
    : opts_(std::move(opts)), fs_(fs), plat_(plat), ts_(ts), log_(log), budgets_(fs, opts_.pst_root), pst_(fs, opts_.pst_root, budgets_), provisioner_(pst_, plat, fs), orchestrator_(plat, ts), timeline_(5000), northbound_spool_(
                                                                                                                                                                                                                      fs,
                                                                                                                                                                                                                      [&] {
                                                                                                                                                                                                                          SpoolConfig c;
                                                                                                                                                                                                                          c.dir = opts_.pst_root + "/state/istate/spool";
                                                                                                                                                                                                                          c.max_bytes = opts_.spool_max_bytes;
                                                                                                                                                                                                                          c.segment_bytes = 4 * 1024 * 1024;
                                                                                                                                                                                                                          return c;
                                                                                                                                                                                                                      }(),
                                                                                                                                                                                                                      &budgets_),
      config_service_(pst_, fs), audit_(fs, opts_.pst_root + "/state/istate/audit.log", 2000), reconciler_(ts)
{
    budgets_.set_budget("spool", uint64_t(opts_.budget_spool));
    budgets_.set_budget("logs", uint64_t(opts_.budget_logs));
    budgets_.set_budget("ota", uint64_t(opts_.budget_ota));
    budgets_.set_budget("backup", uint64_t(opts_.budget_backup));
    // Before any spoke can ask for its config.
    config_service_.set_validator("networkd", [](const JValue& doc) {
        std::vector<std::string> out;
        for (const auto& i : networkd::settings::validate(doc)) out.push_back("[" + i.path + "] " + i.message);
        return out;
    });
    // An interrupted restore first: if it holds network settings on trial, the
    // guard then puts the previous ones back.
    auto restored = config_backup_.finish_pending();
    if (!restored.ok()) log_.critical("istate", "an interrupted restore could not be finished: " + restored.error.str());
    else if (*restored) log_.warning("istate", "finished a configuration restore that a restart had interrupted");
    undone_at_start_ = config_service_.guard_changes("networkd", networkd::settings::can_cut_connectivity, ts_, [this] {
        const HqSession::State s = hq_session_.state();
        return s != HqSession::State::Disconnected && s != HqSession::State::Backoff;
    });
}

/// @brief Mount, provision, seed and start the fleet in dependency order.
/// @param default_yaml Image default YAML per daemon.
/// @return True when the platform is usable; false only when unusable.
bool IstateCore::boot(const std::map<std::string, std::string>& default_yaml)
{
    // 1. Mount and validate /pst; corrupt → redundant copy; both fail → boot
    // unprovisioned and report, never fail to boot (§11).
    auto mount = pst_.mount();
    if (!mount.corrupt.empty())
    {
        log_.critical("istate", "/pst unrecoverable files: booting unprovisioned", {{"files", std::to_string(mount.corrupt.size())}});
        timeline_.append("boot", "istate", "{\"pst_corrupt\":true}", ts_);
        pending_alarms_.push_back({INSTR_ALARM_ISTATE_PST_CORRUPT, std::to_string(mount.corrupt.size()) + " /pst file(s) failed both copies"});
    }
    // Unclean shutdown detection via the clean-shutdown marker (§11). The
    // marker lives under /pst/state/istate — /run is tmpfs and would be empty on
    // every boot, which would report every boot as unclean.
    observed_clean_shutdown_ = fs_.exists(clean_shutdown_marker_path());
    if (!observed_clean_shutdown_)
    {
        log_.warning("istate", "previous shutdown was not clean");
        timeline_.append("boot", "istate", "{\"unclean_shutdown\":true}", ts_);
        pending_alarms_.push_back({INSTR_ALARM_ISTATE_UNCLEAN_SHUTDOWN, "previous shutdown left no clean-shutdown marker"});
        northbound_spool_.enqueue(SpoolPriority::Event, "{\"kind\":\"unclean_shutdown\"}", ts_.mono_ns());
    }
    // Clear it for this run: a crash now leaves no marker for the next boot.
    fs_.remove(clean_shutdown_marker_path(), false);
    if (pst_.factory_reset_ordered())
    {
        log_.critical("istate", "an ordered factory reset did not happen during this boot: instr-factory-reset.service failed or is missing");
        timeline_.append("reset", "istate", "{\"type\":\"factory\",\"ok\":false}", ts_);
    }
    if (!undone_at_start_.empty()) change_event({undone_at_start_, "reverted", "the device restarted before the change was confirmed"});
    // 2. Virgin detection + default seeding.
    if (mount.virgin)
    {
        Error e = pst_.seed_defaults(default_yaml);
        if (!e.ok()) log_.error("istate", "default seeding failed: " + e.str());
        timeline_.append("boot", "istate", "{\"virgin\":true,\"seeded\":true}", ts_);
    }
    else
    {
        // 2b. Config migration on the first boot after an update (§6, §7.9),
        // driven by .schema-version. A release that adds keys must not leave a
        // device running without them, and must not overwrite operator edits
        // while adding them — merge_release adds only what is missing.
        migrate_config(default_yaml);
    }

    // 3. Load persisted schemas for config validation (registered by wiring).
    // 4. Provisioning state machine (§6.2).
    auto enrolled = provisioner_.run_first_boot([this](const DeviceIdentity& id) {
        // HQ enrollment round-trip: over the tunnel when available; without the
        // tunnel the device stays operational and enrollment retries (R10).
        if (hq_send_)
        {
            JValue req = JValue::object();
            req.set("identity", JValue(id.hostname));
            req.set("pubkey", JValue(id.pubkey_b64()));
            req.set("factory_sig", JValue(id.factory_sig));
            // Synchronous enrollment via the HQ session is wired in production; the
            // simulated HQ responds through the same callback.
            if (hq_send_("enroll", req.dump()))
            {
                TunnelConfig t;
                t.hq_endpoint = "hq:51820";
                t.valid = true;
                return Result<TunnelConfig>::good(t);
            }
            return Result<TunnelConfig>::fail(Errc::Unavailable, "HQ unreachable for enrollment", "enroll");
        }
        return Result<TunnelConfig>::fail(Errc::Unavailable, "no HQ transport wired", "enroll");
    });
    if (enrolled.ok())
        log_.info("istate", "provisioning state: " + std::string(provisioner_.state_name(provisioner_.state())));
    else
        log_.warning("istate", "enrollment deferred: " + enrolled.error.str());

    // 5. Orchestrate the spokes (observation daemons start first, §7.1).
    // Liveness is a ping over each spoke's own channel; the answer arrives as
    // a pong in on_spoke_msg.
    orchestrator_.set_ping_fn([this](const std::string& daemon, uint64_t nonce) {
        if (!relay_to_spoke_) return false;
        transport::GenericHubMsg m;
        m.has_command = true;
        m.command.set_op("liveness-ping");
        m.command.set_json_args("{\"nonce\":" + std::to_string(nonce) + "}");
        m.command.set_issued_by("istate");
        return relay_to_spoke_(daemon, m);
    });
    orchestrator_.declare_spokes(startup_order());
    orchestrator_.start_all();

    // 6. Open the northbound spool; HQ session is last and never a precondition.
    Error se = northbound_spool_.open();
    if (!se.ok()) log_.error("istate", "northbound spool failed: " + se.str());

    // 7. The daemons istate's watchdog keep-alive depends on (see main.cpp).
    orchestrator_.set_required({"faults", "monitord", "hardware", "networkd"});

    // Alarms observed during boot are raised now that the relay exists. They
    // are queued rather than dropped: the Alarms daemon starts after istate,
    // so a boot-time condition would otherwise be silently lost.
    for (const auto& a : pending_alarms_) raise_alarm(a.first, a.second);
    pending_alarms_.clear();

    audit_.load();
    audit_.append("istate", "boot", "boot", "{\"version\":\"" INSTR_VERSION "\"}", ts_);
    audit_.persist();
    timeline_.append("boot", "istate", "{\"version\":\"" INSTR_VERSION "\"}", ts_);
    ops_.start();
    return true;
}

/// @brief Bring an older configuration up to this release's schema.
/// @param default_yaml Image default YAML per daemon.
void IstateCore::migrate_config(const std::map<std::string, std::string>& default_yaml)
{
    const std::string on_disk = pst_.schema_version();
    if (on_disk == kConfigSchemaVersion) return;
    auto added = pst_.migrate(default_yaml);
    Error e = pst_.set_schema_version(kConfigSchemaVersion);
    if (!e.ok()) log_.error("istate", "schema version write failed: " + e.str());
    log_.info("istate", "config migrated " + on_disk + " → " + kConfigSchemaVersion + ": " + std::to_string(added.size()) + " new keys");
    JValue ev = JValue::object();
    ev.set("from", JValue(on_disk));
    ev.set("to", JValue(std::string(kConfigSchemaVersion)));
    JValue keys = JValue::array();
    for (const auto& a : added) keys.push(JValue(a));
    ev.set("added_keys", keys);
    timeline_.append("config", "istate", ev.dump(), ts_);
    northbound_spool_.enqueue(SpoolPriority::Event, ev.dump(), ts_.mono_ns());
    audit_.append("istate", "update", "config_migration", ev.dump(), ts_);
}

/// @brief Restore a checked configuration and push it to every daemon.
/// @param files Configuration files.
/// @param schema_version Schema version they were written under.
/// @param actor Who asked.
/// @return ok(), or why nothing was changed.
Error IstateCore::restore_config(const ConfigBackup::Files& files, const std::string& schema_version, const std::string& actor)
{
    auto docs = config_backup_.documents(files);
    Error e = docs.error;
    ConfigService::SetResult r;
    if (e.ok())
    {
        r = config_service_.replace(*docs, [&] { return config_backup_.commit(files, schema_version); });
        if (!r.ok) e = Error::make(Errc::InvalidArgument, r.error, "restore");
    }
    JValue detail = JValue::object();
    detail.set("files", JValue(double(files.size())));
    detail.set("ok", JValue(e.ok()));
    if (!e.ok()) detail.set("error", JValue(e.message));
    if (!r.change_id.empty()) detail.set("change_id", JValue(r.change_id));
    audit_.append(actor, "backup", "restore", detail.dump(), ts_);
    audit_.persist();
    timeline_.append("backup", actor, detail.dump(), ts_);
    if (!e.ok()) return e;
    if (default_provider_) migrate_config(default_provider_());
    for (const auto& d : startup_order()) config_changed(d); // network settings on trial follow in a second
    return e;
}

/// @brief Stop spokes, persist, write the clean-shutdown marker.
void IstateCore::shutdown()
{
    ops_.begin_stop();
    closing_ = true;
    ops_.stop();
    // The spokes keep running and re-attach to the next istate; stopping units
    // is systemd's business (§7.1).
    write_clean_shutdown_marker();
}

/// @brief Re-stamp spooled data when a time source acquires lock.
/// @param source Lock source name.
/// @param offset_ns Wall-clock correction in nanoseconds.
/// @return Number of pending records re-stamped.
size_t IstateCore::on_time_lock(const std::string& source, int64_t offset_ns)
{
    time_policy_.locked = true;
    time_policy_.current_source = source;
    // Reconciliation: spooled data, alarms, logs re-stamped; history never
    // reordered (§4).
    size_t n = reconciler_.reconcile(offset_ns, source);
    log_.info("istate", "time lock via " + source + "; re-stamped " + std::to_string(n) + " records");
    return n;
}

/// @brief Route a spoke frame by type (telemetry/faults/alarms/logs/events).
/// @param msg Spoke frame routed by type.
void IstateCore::on_spoke_msg(const transport::GenericSpokeMsg& msg)
{
    // First message from a spoke ⇒ it is alive and attached.
    orchestrator_.note_spoke_activity(msg.daemon);
    if (msg.type == "config_request")
    {
        // R4: the spoke never opens /pst; istate reads and delivers.
        deliver_config(msg.daemon);
        return;
    }
    else if (msg.type == "pong")
    {
        // Liveness answer (§3.1, §7.1): proves the spoke's event loop is turning,
        // not merely that its process exists.
        uint64_t nonce = 0;
        auto j = json_parse(msg.payload_json);
        if (j.ok())
        {
            if (const JValue* v = (*j).find("nonce")) nonce = uint64_t(v->as_number());
        }
        orchestrator_.note_pong(msg.daemon, nonce);
        return;
    }
    else if (msg.type == "config_ack")
    {
        auto j = json_parse(msg.payload_json);
        ConfigAckState st;
        if (j.ok())
        {
            if (const JValue* v = (*j).find("revision")) st.revision = uint64_t(v->as_number());
            if (const JValue* v = (*j).find("applied")) st.applied = v->as_bool();
            if (const JValue* v = (*j).find("reason")) st.reason = v->as_string();
        }
        {
            std::lock_guard<std::mutex> lk(config_mu_);
            config_acks_[msg.daemon] = st;
        }
        if (msg.daemon == "networkd") change_event(config_service_.change_acked(st.revision, st.applied, st.reason));
        if (!st.applied)
        {
            // A spoke that refused its configuration is running on the previous
            // one: say so loudly rather than assuming the push landed (§9).
            log_.error("istate", "config rejected by " + msg.daemon + ": " + st.reason);
            timeline_.append("config", msg.daemon, "{\"config_rejected\":true,\"reason\":\"" + st.reason + "\"}", ts_);
            northbound_spool_.enqueue(SpoolPriority::Event, "{\"kind\":\"config_rejected\",\"daemon\":\"" + msg.daemon + "\"}", ts_.mono_ns());
        }
        return;
    }
    if (msg.type == "sample")
    {
        // monitord → telemetry relay (R1: all traffic through istate).
        transport::GenericHubMsg relay;
        relay.has_relay = true;
        relay.relay.set_source_daemon(msg.daemon);
        relay.relay.set_type("sample");
        relay.relay.set_payload_json(msg.payload_json);
        relay.relay.mutable_ts()->CopyFrom(msg.ts);
        if (relay_to_spoke_) relay_to_spoke_("telemetry", relay);
        // Also spool a compact telemetry record northbound.
        northbound_spool_.enqueue(SpoolPriority::Telemetry, msg.payload_json, msg.ts.mono_ns());
    }
    else if (msg.type == "fault")
    {
        // Faults are protected: never dropped (§11).
        northbound_spool_.enqueue(SpoolPriority::Fault, msg.payload_json, msg.ts.mono_ns());
        timeline_.append("fault", msg.daemon, msg.payload_json, ts_);
    }
    else if (msg.type == "alarm")
    {
        // Alarm state changes go to istate directly as events (§7.6) — protected
        // class, never delayed by batching.
        northbound_spool_.enqueue(SpoolPriority::Alarm, msg.payload_json, msg.ts.mono_ns());
        timeline_.append("alarm", msg.daemon, msg.payload_json, ts_);
        // Snapshot-on-fault requests trigger a bounded diagnostic capture via
        // LogManager (evidence at the moment it matters).
        auto j = json_parse(msg.payload_json);
        if (j.ok())
        {
            if (const JValue* v = (*j).find("needs_snapshot"); v && v->as_bool())
            {
                transport::GenericHubMsg cmd;
                cmd.has_command = true;
                cmd.command.set_op("crash-report");
                cmd.command.set_json_args("{}");
                cmd.command.set_issued_by("istate");
                if (relay_to_spoke_) relay_to_spoke_("logmanager", cmd);
            }
        }
    }
    else if (msg.type == "tail_line")
    {
        // Live tail fanout to HQ and Configuration (§7.1).
        tail_fanout_.publish(msg.payload_json);
        northbound_spool_.enqueue(SpoolPriority::LogRef, msg.payload_json, msg.ts.mono_ns());
    }
    else if (msg.type == "bundle")
    {
        // Bulk transfer by handle: control path carries handle + metadata only.
        northbound_spool_.enqueue(SpoolPriority::LogRef, msg.payload_json, msg.ts.mono_ns());
    }
    else if (msg.type == "ota_event")
    {
        timeline_.append("update", msg.daemon, msg.payload_json, ts_);
        northbound_spool_.enqueue(SpoolPriority::Event, msg.payload_json, msg.ts.mono_ns());
    }
    else if (msg.type == "backup_event")
    {
        timeline_.append("backup", msg.daemon, msg.payload_json, ts_);
        northbound_spool_.enqueue(SpoolPriority::Event, msg.payload_json, msg.ts.mono_ns());
    }
    else if (msg.type == "network_event")
    {
        timeline_.append("network", msg.daemon, msg.payload_json, ts_);
        northbound_spool_.enqueue(SpoolPriority::Event, msg.payload_json, msg.ts.mono_ns());
    }
    else if (msg.type == "health_result") { northbound_spool_.enqueue(SpoolPriority::Telemetry, msg.payload_json, msg.ts.mono_ns()); }
    else if (msg.type == "batch")
    {
        // Telemetry batches: spool northbound (protected of drops: telemetry is
        // the droppable class, §11).
        northbound_spool_.enqueue(SpoolPriority::Telemetry, msg.payload_json, msg.ts.mono_ns());
    }
}

/// @brief Relay a command to a spoke, correlating the ack.
/// @param daemon Spoke to relay to.
/// @param cmd Command to run.
/// @return Resolves with the ack JSON when the spoke answers.
std::future<std::string> IstateCore::relay_command(const std::string& daemon, const common::Command& cmd, uint64_t* id_out)
{
    auto pending = std::make_shared<PendingRelay>();
    pending->daemon = daemon;
    std::future<std::string> fut = pending->promise.get_future();
    uint64_t id;
    {
        std::lock_guard<std::mutex> lk(relay_mu_);
        id = next_relay_id_++;
        pending_relays_[id] = pending;
    }
    if (id_out) *id_out = id;
    common::Command c = cmd;
    c.set_id(id);
    transport::GenericHubMsg m;
    m.has_command = true;
    m.command = c;
    if (relay_to_spoke_ && !relay_to_spoke_(daemon, m))
    {
        std::lock_guard<std::mutex> lk(relay_mu_);
        // Gone already when the session ended meanwhile: on_spoke_gone() answered it.
        if (pending_relays_.erase(id)) pending->promise.set_value("{\"ok\":false,\"error\":{\"code\":\"unavailable\",\"message\":\"spoke not connected\"}}");
    }
    return fut;
}

/// @brief Stop waiting for a relay.
/// @param id Relay id from relay_command().
void IstateCore::forget_relay(uint64_t id)
{
    std::lock_guard<std::mutex> lk(relay_mu_);
    pending_relays_.erase(id);
}

/// @brief A spoke's session ended: fail what was waiting for it.
/// @param daemon Spoke that went away.
void IstateCore::on_spoke_gone(const std::string& daemon)
{
    std::vector<std::shared_ptr<PendingRelay>> lost;
    {
        std::lock_guard<std::mutex> lk(relay_mu_);
        for (auto it = pending_relays_.begin(); it != pending_relays_.end();)
        {
            if (it->second->daemon != daemon)
            {
                ++it;
                continue;
            }
            lost.push_back(it->second);
            it = pending_relays_.erase(it);
        }
    }
    for (auto& p : lost) p->promise.set_value("{\"ok\":false,\"error\":{\"code\":\"unavailable\",\"message\":\"the " + daemon + " daemon went away before it answered\"}}");
}

/// @brief Run a spoke command and wait for its answer.
/// @param daemon Spoke to call.
/// @param op Command name.
/// @param args Its arguments.
/// @param timeout_s Longest wait; 0 = as long as the spoke stays connected.
/// @param keep_going Polled while waiting; false gives up.
/// @return The answer's data, or the error.
Result<JValue> IstateCore::call_spoke(const std::string& daemon, const std::string& op, const JValue& args, int timeout_s, const std::function<bool()>& keep_going)
{
    using R = Result<JValue>;
    if (!relay_to_spoke_) return R::fail(Errc::Unavailable, "the " + daemon + " daemon is not connected", op);
    common::Command cmd;
    cmd.set_op(op);
    cmd.set_json_args(args.dump());
    cmd.set_issued_by("istate");
    uint64_t id = 0;
    auto fut = relay_command(daemon, cmd, &id);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeout_s);
    while (fut.wait_for(std::chrono::milliseconds(100)) != std::future_status::ready)
    {
        const bool late = timeout_s > 0 && std::chrono::steady_clock::now() >= deadline;
        if (!late && !closing_ && (!keep_going || keep_going())) continue;
        forget_relay(id);
        return late ? R::fail(Errc::Unavailable, "the " + daemon + " daemon did not answer in time", op) : R::fail(Errc::Unavailable, "aborted", op);
    }
    auto j = json_parse(fut.get());
    if (!j.ok()) return R::fail(j.error);
    const JValue* data = (*j).find("data");
    if ((*j).get_bool("ok")) return R::good(data ? *data : JValue());
    const JValue* err = (*j).find("error");
    const std::string code = err ? err->get_string("code") : "";
    Errc c = Errc::Internal;
    for (int i = int(Errc::InvalidArgument); i <= int(Errc::Internal); ++i)
        if (code == errc_name(Errc(i))) c = Errc(i);
    return R::fail(c, err ? err->get_string("message") : "no reason given", op);
}

/// @brief Complete a pending relay with a spoke's ack.
/// @param daemon Spoke that acked.
/// @param ack Ack frame.
void IstateCore::on_spoke_ack(const std::string& daemon, const common::Ack& ack)
{
    (void)daemon;
    std::shared_ptr<PendingRelay> pending;
    {
        std::lock_guard<std::mutex> lk(relay_mu_);
        auto it = pending_relays_.find(ack.id());
        if (it != pending_relays_.end())
        {
            pending = it->second;
            pending_relays_.erase(it);
        }
    }
    if (pending)
    {
        CommandResult r;
        r.ok = ack.ok();
        r.error_code = ack.code();
        r.error_message = ack.message();
        r.json_data = ack.json_payload();
        pending->promise.set_value(r.envelope());
    }
}

/// @brief Drain the northbound spool toward HQ.
/// @param max_batch Maximum records this drain.
/// @return The drain report.
NorthboundSpool::DrainReport IstateCore::drain_northbound(size_t max_batch)
{
    if (hq_backpressured_.load())
    {
        NorthboundSpool::DrainReport rep;
        rep.paused = true;
        return rep;
    }
    return northbound_spool_.drain(
        [this](const DiskSpool::Entry& e) {
            if (!hq_send_) return false;
            const char* type = "event";
            switch (e.priority)
            {
            case SpoolPriority::Telemetry: type = "telemetry"; break;
            case SpoolPriority::LogRef: type = "log_ref"; break;
            case SpoolPriority::Fault: type = "fault"; break;
            case SpoolPriority::Alarm: type = "alarm"; break;
            case SpoolPriority::Event: type = "event"; break;
            }
            return hq_send_(type, e.payload);
        },
        max_batch);
}

/// @brief Apply or release HQ backpressure.
/// @param pause True to pause; false to resume draining.
void IstateCore::set_hq_backpressure(bool pause)
{
    hq_backpressured_.store(pause);
    if (pause)
    {
        hq_session_.on_backpressure(true);
        log_.warning("istate", "HQ backpressure: northbound drain paused");
    }
    else { hq_session_.on_backpressure(false); }
}

/// @brief Record a registration handshake result.
/// @param req Registration request.
/// @param accepted Whether the handshake was accepted.
void IstateCore::on_spoke_registration(const common::RegistrationRequest& req, bool accepted)
{
    std::vector<std::string> caps(req.capabilities().begin(), req.capabilities().end());
    if (!accepted)
    {
        // The transport already refused it; record and alarm so the condition is
        // visible rather than merely logged (§11 "proto version mismatch").
        log_.critical("istate", "registration refused for " + req.daemon() + " (proto " + std::to_string(req.proto_schema_version()) + " vs " + std::to_string(transport::kProtoSchemaVersion) + ")");
        timeline_.append("registration", req.daemon(), "{\"refused\":true,\"proto_version\":" + std::to_string(req.proto_schema_version()) + "}", ts_);
        raise_alarm(INSTR_ALARM_ISTATE_PROTO_MISMATCH, req.daemon() + " refused: proto schema " + std::to_string(req.proto_schema_version()) + " != " + std::to_string(transport::kProtoSchemaVersion));
        return;
    }
    std::string reason;
    orchestrator_.register_spoke(req.daemon(), req.build_version(), req.proto_schema_version(), caps, &reason);
    timeline_.append("registration", req.daemon(), "{\"accepted\":true,\"build\":\"" + req.build_version() + "\"}", ts_);
}

/// @brief Declare an alarm through the Alarms relay (never writes the table directly).
/// @param alarm_id Packed alarm identity.
/// @param text Additional text.
void IstateCore::raise_alarm(uint32_t alarm_id, const std::string& text)
{
    if (!relay_to_spoke_) return; // alarms not attached yet; nothing to do
    JValue args = JValue::object();
    args.set("id", JValue(double(alarm_id)));
    args.set("owner", JValue(std::string("istate")));
    args.set("text", JValue(text));
    transport::GenericHubMsg m;
    m.has_command = true;
    m.command.set_op("raise");
    m.command.set_json_args(args.dump());
    m.command.set_issued_by("istate");
    (void)relay_to_spoke_("alarms", m);
}

/// @brief Clear an istate-declared alarm through the relay.
/// @param alarm_id Packed alarm identity.
void IstateCore::clear_alarm(uint32_t alarm_id)
{
    if (!relay_to_spoke_) return;
    JValue args = JValue::object();
    args.set("id", JValue(double(alarm_id)));
    args.set("owner", JValue(std::string("istate")));
    transport::GenericHubMsg m;
    m.has_command = true;
    m.command.set_op("clear");
    m.command.set_json_args(args.dump());
    m.command.set_issued_by("istate");
    (void)relay_to_spoke_("alarms", m);
}

/// @brief Push a daemon's current config over its session.
/// @param daemon Daemon to push to.
/// @return False when the spoke has no open session.
bool IstateCore::deliver_config(const std::string& daemon)
{
    // Taken before the document: what is loaded then contains the change.
    const std::string change = daemon == "networkd" ? config_service_.pending_change() : "";
    auto doc = config_service_.get(daemon);
    if (!doc.ok())
    {
        // No config yet (virgin, or unrecoverable): the spoke keeps its compiled
        // defaults and stays up — never block on configuration (R10).
        log_.warning("istate", "no deliverable config for " + daemon + ": " + doc.error.str());
        return false;
    }
    uint64_t rev;
    {
        std::lock_guard<std::mutex> lk(config_mu_);
        rev = ++config_revisions_[daemon];
    }
    transport::GenericHubMsg m;
    m.has_config = true;
    m.config.set_daemon(daemon);
    m.config.set_yaml((*doc).to_yaml());
    m.config.set_schema_version(pst_.schema_version());
    m.config.set_revision(rev);
    for (const auto& kv : (*doc).origins())
    {
        common::Origin o = common::ORIGIN_DEFAULT;
        switch (kv.second)
        {
        case Origin::Default: o = common::ORIGIN_DEFAULT; break;
        case Origin::App: o = common::ORIGIN_APP; break;
        case Origin::Local: o = common::ORIGIN_LOCAL; break;
        case Origin::Hq: o = common::ORIGIN_HQ; break;
        }
        (*m.config.mutable_origins())[kv.first] = o;
    }
    // Noted first: the answer can arrive before the relay returns.
    if (!change.empty()) config_service_.change_delivered(change, rev);
    const bool sent = relay_to_spoke_ && relay_to_spoke_(daemon, m);
    if (!sent && !change.empty()) config_service_.change_delivered(change, 0);
    return sent;
}

/// @copydoc config_changed
void IstateCore::config_changed(const std::string& daemon)
{
    const std::string waiting = daemon == "networkd" ? config_service_.pending_change() : "";
    if (!waiting.empty()) return change_event({waiting, "pending", "waits for a confirmation"}); // sent by tick_changes()
    (void)deliver_config(daemon);
}

/// @copydoc confirm_change
Error IstateCore::confirm_change(const std::string& change_id, const std::string& actor)
{
    Error e = config_service_.confirm_change(change_id);
    if (!e.ok()) return e;
    JValue detail = JValue::object();
    detail.set("change_id", JValue(change_id));
    audit_.append(actor, "configuration-ui", "config_confirm", detail.dump(), ts_);
    audit_.persist();
    change_event({change_id, "confirmed", "confirmed by " + actor});
    return Error::none();
}

/// @copydoc revert_change
Error IstateCore::revert_change(const std::string& change_id, const std::string& actor)
{
    auto ev = config_service_.revert_change(change_id, "undone by " + actor);
    if (!ev.ok()) return ev.error;
    JValue detail = JValue::object();
    detail.set("change_id", JValue(change_id));
    audit_.append(actor, "configuration-ui", "config_revert", detail.dump(), ts_);
    audit_.persist();
    change_event(*ev);
    return Error::none();
}

/// @copydoc tick_changes
void IstateCore::tick_changes()
{
    ops_.tick();
    if (config_service_.delivery_due()) (void)deliver_config("networkd");
    change_event(config_service_.check_change());
}

/// @copydoc change_event
void IstateCore::change_event(const ConfigService::ChangeEvent& ev)
{
    if (ev.change_id.empty()) return;
    JValue o = JValue::object();
    o.set("kind", JValue("config_change"));
    o.set("daemon", JValue("networkd"));
    o.set("change_id", JValue(ev.change_id));
    o.set("state", JValue(ev.state));
    o.set("reason", JValue(ev.reason));
    log_.warning("istate", "network change " + ev.state + ": " + ev.reason);
    timeline_.append("config_change", "istate", o.dump(), ts_);
    push_event_to_spool(o.dump());
    if (ev.state == "reverted") (void)deliver_config("networkd");
}

/// @brief Push config to every spoke with an open session.
void IstateCore::deliver_config_all()
{
    for (const auto& name : startup_order()) (void)deliver_config(name);
}

/// @brief Last config revision delivered to a daemon.
/// @param daemon Daemon to query.
/// @return The last delivered revision (0 = never).
uint64_t IstateCore::config_revision(const std::string& daemon) const
{
    std::lock_guard<std::mutex> lk(config_mu_);
    auto it = config_revisions_.find(daemon);
    return it == config_revisions_.end() ? 0 : it->second;
}

/// @brief Last delivery ack state for a daemon.
/// @param daemon Daemon to query.
/// @return The last ack state for the daemon.
IstateCore::ConfigAckState IstateCore::config_ack_state(const std::string& daemon) const
{
    std::lock_guard<std::mutex> lk(config_mu_);
    auto it = config_acks_.find(daemon);
    return it == config_acks_.end() ? ConfigAckState{} : it->second;
}

/// @brief Render system info for the Configuration API.
/// @return The system info as JSON.
std::string IstateCore::system_info_json() const
{
    auto fid = plat_.read_factory_identity();
    JValue o = JValue::object();
    o.set("hostname", JValue(provisioner_.identity().hostname));
    o.set("serial", JValue(fid.ok() ? fid->serial : ""));
    o.set("hw_revision", JValue(fid.ok() ? fid->hw_revision : ""));
    o.set("board_variant", JValue(fid.ok() ? fid->board_variant : ""));
    o.set("firmware_version", JValue(INSTR_VERSION));
    o.set("suite_version", JValue(INSTR_VERSION));
    o.set("config_schema_version", JValue(pst_.schema_version()));
    o.set("istate_state", JValue(orchestrator_.degraded() ? "degraded" : "operational"));
    o.set("provisioning_state", JValue(provisioner_.state_name(provisioner_.state())));
    o.set("boot_id", JValue(ts_.boot_id()));
    o.set("boot_count", JValue(double(plat_.boot_count())));
    o.set("clean_shutdown", JValue(last_shutdown_clean()));
    // Capability manifest (§5.1): what this board actually has, from its
    // descriptor — not a fixed list that claims every feature everywhere.
    JValue caps = JValue::array();
    for (const auto& c : capabilities_) caps.push(JValue(c));
    o.set("capabilities", caps);

    // Time sources: which exist on this board and what each is doing (§7.1).
    JValue sources = JValue::array();
    for (const auto& t : const_cast<platform::IPlatform&>(plat_).time_sources())
    {
        JValue s = JValue::object();
        s.set("kind", JValue(t.kind));
        s.set("present", JValue(t.present));
        s.set("locked", JValue(t.locked));
        s.set("offset_ms", JValue(t.offset_ms));
        s.set("quality", JValue(t.quality));
        sources.push(s);
    }
    o.set("time_sources", sources);
    o.set("time_source", JValue(time_policy_.current_source));

    // Measured boot state, where the platform supports it (§10). Absence is
    // reported as absence rather than silently omitted, so HQ can tell an
    // unattested board from one it simply has no data for.
    auto mb = const_cast<platform::IPlatform&>(plat_).measured_boot();
    JValue boot = JValue::object();
    boot.set("available", JValue(mb.available));
    boot.set("mechanism", JValue(mb.mechanism.empty() ? std::string("none") : mb.mechanism));
    boot.set("secure_boot_enabled", JValue(mb.secure_boot_enabled));
    JValue pcrs = JValue::object();
    for (const auto& kv : mb.pcrs) pcrs.set(std::to_string(kv.first), JValue(kv.second));
    boot.set("pcrs", pcrs);
    o.set("measured_boot", boot);

    return o.dump();
}

/// @brief Render the budget usage report.
/// @return The budget usage report as JSON.
std::string IstateCore::budgets_json() const
{
    JValue arr = JValue::array();
    for (const auto& kv : budgets_.budgets())
    {
        JValue o = JValue::object();
        o.set("consumer", JValue(kv.first));
        o.set("limit_bytes", JValue(double(kv.second.limit_bytes)));
        o.set("used_bytes", JValue(double(budgets_.usage(kv.first))));
        o.set("warning", JValue(budgets_.usage(kv.first) >= uint64_t(double(kv.second.limit_bytes) * kv.second.alarm_at_pct)));
        arr.push(o);
    }
    return arr.dump();
}

/// @brief System reset: audit, wipe and reseed, then restart spokes.
/// @param actor Who requested the reset (audit).
/// @return True when performed, or an error.
Result<bool> IstateCore::system_reset(const std::string& actor)
{
    // System reset: wipes system/ and state/, keeps factory/ and backup/,
    // reseeds from image defaults (§6.1).
    std::map<std::string, std::string> defaults;
    // Defaults come from the image set already registered with the wiring.
    if (default_provider_) defaults = default_provider_();
    config_service_.drop_pending_change();
    Error e = pst_.system_reset(defaults);
    if (!e.ok()) return Result<bool>::fail(e);
    audit_.append(actor, "configuration-ui", "reset", "{\"type\":\"system\"}", ts_);
    audit_.persist();
    timeline_.append("config_change", actor, "{\"reset\":\"system\"}", ts_);
    log_.warning("istate", "system reset performed by " + actor);
    return Result<bool>::good(true);
}

/// @brief Factory reset (explicitly gated): ordered now, done by a root unit during the restart that follows.
/// @param actor Who requested the reset (audit).
/// @param confirmation Required confirmation string.
/// @return True when performed, or an error.
Result<bool> IstateCore::factory_reset(const std::string& actor, const std::string& confirmation)
{
    // Manufacturing operation only, explicitly gated (§6.1).
    if (confirmation != "FACTORY-RESET") return Result<bool>::fail(Errc::InvalidArgument, "factory reset requires explicit confirmation string FACTORY-RESET", "factory_reset");
    Error e = ops_.factory_reset(actor);
    return e.ok() ? Result<bool>::good(true) : Result<bool>::fail(e);
}

/// @brief Marker file path.
/// @return The marker file path.
std::string IstateCore::clean_shutdown_marker_path() const
{
    return opts_.pst_root + "/state/istate/clean-shutdown";
}

/// @brief Write the clean-shutdown marker.
void IstateCore::write_clean_shutdown_marker()
{
    fs_.mkdirs(opts_.pst_root + "/state/istate");
    fs_.write(clean_shutdown_marker_path(), std::to_string(ts_.wall_ns()));
    // The suite is now in a clean-shutdown state; system_info reports it.
    observed_clean_shutdown_ = true;
}

} // namespace istate
} // namespace instr