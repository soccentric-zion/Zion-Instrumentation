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
 * @file daemons/networkd/src/daemon.cpp
 * @brief networkd daemon facade: core state, shared command table construction, and spoke channel wiring (REQ §7.2, R8).
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include "instr/networkd/daemon.h"

#include <algorithm>
#include <regex>

namespace instr
{
/// @brief networkd: network settings, firewall and remote access (§7.2).
namespace networkd
{

/// @brief Current configuration.
NetworkdCore::Config NetworkdCore::config() const
{
    std::lock_guard<std::mutex> lk(mu_);
    return cfg_;
}

/// @brief The document in force.
settings::Settings NetworkdCore::current() const
{
    std::lock_guard<std::mutex> lk(mu_);
    return settings_;
}

/// @copydoc apply_locked
Error NetworkdCore::apply_locked(const settings::Settings& s)
{
    const std::vector<std::string> errors = applier_->apply(s, s.ssh_enabled || ssh_.any_active(wall_now_s()));
    settings_ = s;
    configured_ = true;
    last_apply_s_ = wall_now_s();
    last_error_.clear();
    for (const auto& e : errors) last_error_ += (last_error_.empty() ? "" : "; ") + e;
    if (last_error_.empty()) return Error::none();
    return Error::make(Errc::Io, last_error_, "networkd apply");
}

/// @brief Apply the current document again.
Error NetworkdCore::apply()
{
    std::lock_guard<std::mutex> lk(mu_);
    if (!configured_) return Error::make(Errc::Unavailable, "no settings received from istate yet", "networkd apply");
    return apply_locked(settings_);
}

/// @brief Check and apply the document delivered by istate.
/// @param doc Parsed, schema-validated document.
/// @return ok(), or every problem found while checking or applying.
Error NetworkdCore::apply_config(const ConfigDocument& doc)
{
    auto json = json_from_yaml_text(doc.to_yaml());
    if (!json.ok()) return json.error;
    std::string problems;
    for (const auto& i : settings::validate(*json)) problems += " [" + i.path + "] " + i.message + ";";
    if (!problems.empty()) return Error::make(Errc::InvalidArgument, "configuration rejected (networkd):" + problems, "networkd config");

    Config c;
    c.enabled = doc.get_bool("enabled", true);
    c.remote_ssh_max_ttl_s = uint32_t(doc.get_int("remote_ssh_max_ttl_s", 8 * 3600));
    c.connectivity_probe_interval_s = doc.get_double("connectivity_probe_interval_s", 10.0);
    c.ssh_sweep_interval_s = doc.get_double("ssh_sweep_interval_s", 30.0);
    Error e;
    std::function<void(const Config&)> listener;
    {
        std::lock_guard<std::mutex> lk(mu_);
        cfg_ = c;
        listener = on_config_;
        ssh_.set_max_ttl_s(c.remote_ssh_max_ttl_s);
        e = apply_locked(settings::parse(*json));
    }
    if (listener) listener(c);
    JValue detail = JValue::object();
    detail.set("ok", JValue(e.ok()));
    if (!e.ok()) detail.set("error", JValue(e.message));
    emit({{"settings_applied", detail.dump()}});
    return e;
}

/// @brief Add a firewall rule until the next delivery.
/// @param rule Rule in the shape of the document.
/// @return ok(), or why it was refused.
Error NetworkdCore::add_runtime_rule(const JValue& rule)
{
    JValue rules = JValue::array(), firewall = JValue::object(), doc = JValue::object();
    rules.push(rule);
    firewall.set("rules", rules);
    doc.set("firewall", firewall);
    for (const auto& i : settings::validate(doc)) return Error::make(Errc::InvalidArgument, i.message, i.path);
    std::lock_guard<std::mutex> lk(mu_);
    settings::Settings next = settings_;
    next.rules.push_back(settings::parse(doc).rules.front());
    return apply_locked(next);
}

/// @brief Open a time-boxed SSH window.
/// @param operator_name Who asked for it.
/// @param ttl_s Requested lifetime.
/// @return The window, or why it could not be opened.
Result<SshWindow> NetworkdCore::open_ssh(const std::string& operator_name, uint64_t ttl_s)
{
    Result<SshWindow> w;
    {
        std::lock_guard<std::mutex> lk(mu_);
        const bool has_key = std::any_of(settings_.authorized_keys.begin(), settings_.authorized_keys.end(), [](const settings::UserKeys& u) { return !u.keys.empty(); });
        if (!has_key) return Result<SshWindow>::fail(Errc::Unavailable, "no authorized key is set, so nobody could log in", "ssh-open");
        w = ssh_.open(operator_name, ttl_s, wall_now_s());
        if (!w.ok()) return w;
        Error e = apply_locked(settings_);
        if (!e.ok()) return Result<SshWindow>::fail(e);
    }
    JValue detail = JValue::object();
    detail.set("operator", JValue(operator_name));
    detail.set("expires_unix_s", JValue(double(w->expires_unix_s)));
    emit({{"remote_access_opened", detail.dump()}});
    return w;
}

/// @brief Close every SSH window.
/// @return ok(), or what went wrong.
Error NetworkdCore::close_ssh()
{
    std::lock_guard<std::mutex> lk(mu_);
    if (!ssh_.any_active(wall_now_s())) return Error::none();
    ssh_.close_all();
    return apply_locked(settings_);
}

/// @brief Open SSH windows.
std::vector<SshWindow> NetworkdCore::ssh_windows() const
{
    std::lock_guard<std::mutex> lk(mu_);
    return ssh_.active(wall_now_s());
}

/// @brief Hand events to the sink.
void NetworkdCore::emit(const std::vector<std::pair<std::string, std::string>>& events)
{
    std::function<void(const std::string&, const std::string&)> sink;
    {
        std::lock_guard<std::mutex> lk(mu_);
        sink = event_sink_;
    }
    if (!sink) return;
    for (const auto& e : events) sink(e.first, e.second);
}

/// @brief Expire SSH windows and return the events to emit.
/// @return Events to emit upward.
std::vector<std::pair<std::string, std::string>> NetworkdCore::sweep_remote_access()
{
    std::vector<std::pair<std::string, std::string>> events;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (const auto& w : ssh_.sweep(wall_now_s()))
        {
            // Expiry is customer-visible: the window was alarm-visible when opened,
            // so its close must be too (§7.2, §10).
            JValue detail = JValue::object();
            detail.set("operator", JValue(w.operator_name));
            events.emplace_back("remote_access_expired", detail.dump());
        }
        if (!events.empty() && !ssh_.any_active(wall_now_s()))
        {
            (void)apply_locked(settings_);
            events.emplace_back("remote_access_closed", "{}");
        }
    }
    emit(events);
    return events;
}

/// @brief Interfaces of the document, best uplink first.
std::vector<std::string> NetworkdCore::ranking() const
{
    std::vector<RankedInterface> cfgs;
    for (const auto& i : current().interfaces) cfgs.push_back({i.name, i.metric});
    std::vector<Reachability> probes;
    for (const auto& i : plat_.interfaces()) probes.push_back({i.name, i.up && i.link, 0});
    return ConnectivityRanker::rank(cfgs, probes);
}

/// @brief Compare link state with the last look; returns events to emit.
/// @return Events to emit upward.
std::vector<std::pair<std::string, std::string>> NetworkdCore::probe_connectivity()
{
    std::vector<std::pair<std::string, std::string>> events;
    const auto ranked = ranking();
    {
        std::lock_guard<std::mutex> lk(mu_);
        const bool first = links_.empty();
        std::map<std::string, bool> now;
        for (const auto& i : plat_.interfaces())
        {
            now[i.name] = i.up && i.link;
            auto was = links_.find(i.name);
            if (first || (was != links_.end() && was->second == now[i.name]) || (was == links_.end() && !now[i.name])) continue;
            JValue detail = JValue::object();
            detail.set("iface", JValue(i.name));
            events.emplace_back(now[i.name] ? "iface_up" : "iface_down", detail.dump());
        }
        links_ = now;
        if (ranked != last_rank_)
        {
            last_rank_ = ranked;
            JValue order = JValue::array();
            for (const auto& r : ranked) order.push(JValue(r));
            JValue detail = JValue::object();
            detail.set("order", order);
            events.emplace_back("interface_priority", detail.dump());
        }
    }
    emit(events);
    return events;
}

/// @brief Render effective state as JSON.
/// @return The effective state as JSON.
std::string NetworkdCore::status_json() const
{
    const auto live = plat_.interfaces();
    std::lock_guard<std::mutex> lk(mu_);
    JValue out = JValue::object();
    JValue applied = JValue::object();
    applied.set("configured", JValue(configured_));
    applied.set("ok", JValue(configured_ && last_error_.empty()));
    applied.set("error", JValue(last_error_));
    applied.set("at_unix_s", JValue(double(last_apply_s_)));
    // "recorded": simulated platform, nothing on this machine was changed.
    applied.set("mode", JValue(applier_->mode()));
    out.set("applied", applied);

    JValue ifaces = JValue::array();
    for (const auto& i : live)
    {
        JValue o = JValue::object();
        o.set("name", JValue(i.name));
        o.set("up", JValue(i.up));
        o.set("link", JValue(i.link));
        o.set("mac", JValue(i.mac));
        JValue addrs = JValue::array();
        for (const auto& a : i.addrs) addrs.push(JValue(a));
        o.set("addresses", addrs);
        const bool listed = std::any_of(settings_.interfaces.begin(), settings_.interfaces.end(), [&](const settings::Interface& c) { return c.name == i.name; });
        o.set("listed", JValue(listed));
        ifaces.push(o);
    }
    out.set("interfaces", ifaces);

    JValue tunnels = JValue::array();
    const auto keys = applier_->public_keys();
    for (const auto& t : settings_.wireguard)
    {
        JValue o = JValue::object();
        o.set("name", JValue(t.name));
        o.set("enabled", JValue(t.enabled));
        auto k = keys.find(t.name);
        o.set("public_key", JValue(k == keys.end() ? std::string() : k->second));
        const bool up = std::any_of(live.begin(), live.end(), [&](const platform::IfaceInfo& i) { return i.name == t.name; });
        o.set("present", JValue(up));
        tunnels.push(o);
    }
    out.set("wireguard", tunnels);

    const auto windows = ssh_.active(wall_now_s());
    JValue ssh = JValue::object();
    ssh.set("enabled", JValue(settings_.ssh_enabled));
    ssh.set("open", JValue(settings_.ssh_enabled || !windows.empty()));
    JValue arr = JValue::array();
    for (const auto& w : windows)
    {
        JValue o = JValue::object();
        o.set("operator", JValue(w.operator_name));
        o.set("opened_unix_s", JValue(double(w.opened_unix_s)));
        o.set("expires_unix_s", JValue(double(w.expires_unix_s)));
        arr.push(o);
    }
    ssh.set("windows", arr);
    out.set("ssh", ssh);
    return out.dump();
}

// ---------------- command table (runtime-only) ----------------

/// @brief Build the networkd ctrl command table.
/// @param core Domain core the table reads from.
/// @return The command table.
CommandTable build_networkd_table(NetworkdCore* core)
{
    auto section = [core](const char* name) {
        auto j = json_parse(core->status_json());
        const JValue* v = j.ok() ? (*j).find(name) : nullptr;
        return v ? CommandResult::good(v->dump()) : CommandResult::err(Errc::Internal, "status render failed");
    };
    auto done = [](const Error& e, const char* reply) { return e.ok() ? CommandResult::good(std::string(reply)) : CommandResult::from_error(e); };
    CommandTable t;
    t.add({"status", "last apply, live interfaces, tunnels and SSH state", {}, [core](const std::string&) { return CommandResult::good(core->status_json()); }});
    t.add({"ifaces", "live interfaces", {}, [section](const std::string&) { return section("interfaces"); }});
    t.add({"apply-plan", "apply the current settings again", {}, [core, done](const std::string&) { return done(core->apply(), "{\"applied\":true}"); }});
    t.add({"firewall-get", "the nftables script in force", {}, [core](const std::string&) {
               const settings::Settings s = core->current();
               JValue o = JValue::object();
               o.set("nftables", JValue(settings::render_nftables(s, s.ssh_enabled || !core->ssh_windows().empty())));
               return CommandResult::good(o.dump());
           }});
    t.add({"firewall-add",
           "add a firewall rule until the next settings change (persistent rules go through istate)",
           {{"action", true, "allow|deny"}, {"protocol", false, "tcp|udp|any"}, {"ports", false, "port, range or list, e.g. 502 or 5000-5010,8883"}, {"source", false, "address or CIDR (any)"}, {"interface", false, "incoming interface (all)"}},
           [core, done](const std::string& args) {
               auto a = args_object(args);
               if (!a.ok()) return CommandResult::from_error(a.error);
               static const std::regex ports("^[0-9]{1,5}(-[0-9]{1,5})?(,[0-9]{1,5}(-[0-9]{1,5})?)*$"), iface("^[A-Za-z0-9][A-Za-z0-9_.-]{0,14}$");
               // These arguments did not pass the document schema.
               const std::string action = (*a).get_string("action"), protocol = (*a).get_string("protocol", "any");
               std::string port = (*a).get_string("ports");
               if (const JValue* p = (*a).find("ports"); p && p->is_number()) port = std::to_string((*a).get_int("ports"));
               const std::string in = (*a).get_string("interface");
               if (action != "allow" && action != "deny") return CommandResult::err(Errc::InvalidArgument, "action must be allow|deny");
               if (protocol != "tcp" && protocol != "udp" && protocol != "any") return CommandResult::err(Errc::InvalidArgument, "protocol must be tcp|udp|any");
               if (!port.empty() && (port.size() > 128 || !std::regex_match(port, ports))) return CommandResult::err(Errc::InvalidArgument, "ports must look like 502 or 5000-5010,8883");
               if (!in.empty() && (in.size() > 15 || !std::regex_match(in, iface))) return CommandResult::err(Errc::InvalidArgument, "not an interface name");
               JValue rule = JValue::object();
               rule.set("action", JValue(action));
               rule.set("protocol", JValue(protocol));
               rule.set("ports", JValue(port));
               rule.set("source", JValue((*a).get_string("source")));
               rule.set("interface", JValue(in));
               return done(core->add_runtime_rule(rule), "{\"added\":true}");
           }});
    t.add({"ssh-open", "open a time-boxed, attributed inbound SSH window", {{"operator", true, "named operator for attribution"}, {"ttl_s", true, "window TTL 1s..24h"}}, [core](const std::string& args) {
               auto a = args_object(args);
               if (!a.ok()) return CommandResult::from_error(a.error);
               const double ttl = (*a).get_number("ttl_s", 0);
               auto w = core->open_ssh((*a).get_string("operator"), ttl > 0 && ttl < 1e9 ? uint64_t(ttl) : 0);
               if (!w.ok()) return CommandResult::from_error(w.error);
               JValue o = JValue::object();
               o.set("operator", JValue(w->operator_name));
               o.set("expires_unix_s", JValue(double(w->expires_unix_s)));
               return CommandResult::good(o.dump());
           }});
    t.add({"ssh-close", "close all inbound SSH windows", {}, [core, done](const std::string&) { return done(core->close_ssh(), "{\"closed\":true}"); }});
    t.add({"ssh-list", "SSH state and open windows", {}, [section](const std::string&) { return section("ssh"); }});
    t.add({"tunnel-status", "WireGuard tunnels and their public keys", {}, [section](const std::string&) { return section("wireguard"); }});
    t.add({"time-policy-render", "the chrony sources in force", {}, [core](const std::string&) {
               const auto files = settings::render(core->current(), false, {});
               const auto f = files.find(std::string(settings::kZionNetDir) + "/chrony/zion.sources");
               JValue o = JValue::object();
               o.set("chrony_sources", JValue(f == files.end() ? std::string() : f->second.text));
               return CommandResult::good(o.dump());
           }});
    t.add({"failover-rank", "interfaces by metric and link state, best first", {}, [core](const std::string&) {
               JValue arr = JValue::array();
               for (const auto& name : core->ranking()) arr.push(JValue(name));
               return CommandResult::good(arr.dump());
           }});
    return t;
}

// ---------------- spoke ----------------

/// @brief Wire the channel, config sink and handlers together.
/// @param core Domain core.
/// @param log Logger.
/// @param table Command table.
/// @param hub_target istate gRPC target.
/// @param build_version Build version to advertise.
NetworkdSpoke::NetworkdSpoke(NetworkdCore* core, Logger* log, const CommandTable* table, const std::string& hub_target, const std::string& build_version) : core_(core), log_(log), table_(table)
{
    SpokeChannel<networkd::NetworkHub, networkd::NetworkSpokeFrame, networkd::NetworkHubFrame>::Options o;
    o.target = hub_target;
    o.daemon = "networkd";
    o.build_version = build_version;
    o.capabilities = {"wired", "wireless", "firewall", "tunnel", "time-servers", "ssh"};
    channel_ = std::make_unique<SpokeChannel<networkd::NetworkHub, networkd::NetworkSpokeFrame, networkd::NetworkHubFrame>>(std::move(o), *log);
    channel_->set_hub_handler([this](const networkd::NetworkHubFrame& hf) {
        if (hf.has_command())
        {
            common::Ack ack = dispatch_to_ack(table_, hf.command());
            channel_->send_ack(ack);
        }
    });
    core_->set_event_sink([this](const std::string& kind, const std::string& detail) {
        networkd::NetworkEvent ev;
        ev.set_kind(kind);
        ev.set_detail_json(detail);
        send_event(ev);
    });
    // Until a schema is installed, only the cross-field rules are checked.
    // A packaging slip must not leave a daemon running unconfigured (R10).
    set_schema(JValue::object());
}

/// @brief Install the schema every config delivery must satisfy.
/// @param schema Schema every config delivery must satisfy.
void NetworkdSpoke::set_schema(JValue schema)
{
    // No automatic way back here: a bad document is refused before anything is
    // applied, and istate undoes a change that failed (§7.2). A time server that
    // cannot be set must not take a new SSH key with it.
    config_sink_ = std::make_unique<ConfigSink>("networkd", std::move(schema), [this](const ConfigDocument& doc) { return core_->apply_config(doc); }, /*restore=*/false);
    channel_->set_config_handler([this](const common::ConfigDelivery& delivery) { return config_sink_->deliver(delivery.yaml(), delivery.revision()); });
}

/// @brief Start the transport channel.
void NetworkdSpoke::start()
{
    channel_->start();
}
/// @brief Stop the transport channel.
void NetworkdSpoke::stop()
{
    channel_->stop();
}

/// @brief Queue a network event to istate.
/// @param ev Network event to queue.
void NetworkdSpoke::send_event(const networkd::NetworkEvent& ev)
{
    channel_->enqueue([ev](networkd::NetworkSpokeFrame& f) { *f.mutable_event() = ev; });
}

} // namespace networkd
} // namespace instr