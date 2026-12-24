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
 * @file daemons/istate/src/main.cpp
 * @brief istate daemon main (REQ §7.1). The hub: /pst, provisioning, orchestration,
 *
 * config service, spool, HQ session, hub gRPC server, ctrl server.
 *
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include <cstdio>
#include <set>

#include "instr/alarms_gen.h"
#include "instr/common/config_sink.h"
#include "instr/common/daemon_skeleton.h"
#include "instr/common/log.h"
#include "instr/common/version_gen.h"
#include "instr/ctrl/ctrl.h"
#include "instr/istate/core.h"
#include "instr/istate/table.h"
#include "instr/istate/hq_client.h"
#include "instr/istate/hubs.h"
#include "instr/platform/descriptors.h"
#include "instr/platform/factory.h"
#include "instr/common/filesystem.h"
#include <grpcpp/grpcpp.h>

namespace
{
// Default YAML set shipped in the image (§6: seeds /pst on first boot).
/// @brief Load the image default YAML set for seeding and system reset.
/// @param fs Filesystem to read from.
/// @param dir Directory holding the default YAML set.
/// @return The image default YAML per daemon.
std::map<std::string, std::string> load_defaults(instr::IFileSystem& fs, const std::string& dir)
{
    std::map<std::string, std::string> out;
    auto daemons = fs.list_dir(dir);
    if (!daemons.ok()) return out;
    for (const auto& d : *daemons)
    {
        auto txt = fs.read(dir + "/" + d + "/config.yaml");
        if (txt.ok()) out[d] = *txt;
    }
    return out;
}

} // namespace

/// @brief istate entry: parse args, boot the core, serve until stopped.
int main(int argc, char** argv)
{
    auto args = instr::parse_daemon_args(argc, argv, "istate");
    if (args.help)
    {
        std::printf("istate — the hub: state, provisioning, config, orchestration, external face\n"
                    "usage: istate [--socket PATH] [--root PATH] [--help]\n");
        return 0;
    }
    std::atomic<bool> stop{false};
    instr::install_signal_handlers(stop);
    instr::StderrSink sink;
    instr::SystemTimeSource ts;
    instr::Logger log(sink, ts);

    const std::string& root = args.root; // "" is the real root; see DaemonArgs::root
    std::string run_dir = root + "/run/instrumentation";
    instr::NativeFileSystem fs;
    fs.mkdirs(run_dir);

    instr::istate::IstateOptions opts;
    opts.pst_root = root + "/pst";
    opts.run_dir = run_dir;
    opts.build_version = INSTR_VERSION;
    // §5: the same binary runs against the simulated platform on a build host.
    bool platform_known = true;
    auto plat_owned = instr::platform::make_platform(args.platform, root, &platform_known);
    if (!platform_known) log.warning(args.name, "unknown --platform '" + args.platform + "', using native");
    instr::platform::IPlatform& plat = *plat_owned;
    instr::istate::IstateCore core(opts, fs, plat, ts, log);

    auto defaults = load_defaults(fs, root + "/usr/share/instrumentation/defaults");
    core.set_default_provider([defaults] { return defaults; });
    core.config_backup().set_schemas([&fs, root](const std::string& daemon) { return instr::load_daemon_schema(fs, root, daemon); });
    // Capability manifest (§5.1): the board's descriptor is the source of
    // truth for what this target has, so istate reports honestly instead of
    // accepting a call it cannot serve.
    {
        auto caps_txt = fs.read(root + "/etc/instrumentation/capabilities.yaml");
        auto caps_schema_txt = fs.read(root + "/usr/share/instrumentation/schemas/capability.schema.json");
        instr::JValue caps_schema = instr::JValue::object();
        if (caps_schema_txt.ok())
        {
            auto parsed = instr::load_schema_text(*caps_schema_txt);
            if (parsed.ok()) caps_schema = *parsed;
        }
        if (caps_txt.ok())
        {
            auto manifest = instr::platform::load_capability_manifest(*caps_txt, caps_schema, "capabilities.yaml");
            if (manifest.ok()) { core.set_capabilities(manifest->capabilities); }
            else { log.error("istate", "capability manifest rejected: " + manifest.error.str() + " — reporting no optional capabilities"); }
        }
        else { log.warning("istate", "no capability manifest installed — reporting no optional capabilities"); }
    }

    // Refuse a bad document when it is set, not when its daemon reads it.
    for (const auto& d : defaults)
    {
        auto schema = instr::load_daemon_schema(fs, root, d.first);
        if (schema.ok()) { core.config_service().set_schema(d.first, *schema); }
        else { log.warning("istate", "no JSON Schema installed for " + d.first + ": " + schema.error.str()); }
    }

    auto table = build_istate_table(&core);
    std::string ctrl_path = args.socket_override.empty() ? run_dir + "/istate-ctrl.sock" : args.socket_override;
    instr::ctrl::CtrlServer ctrl(&table, ctrl_path);
    auto e = ctrl.start();
    if (!e.ok())
    {
        std::fprintf(stderr, "istate: ctrl server failed: %s\n", e.str().c_str());
        return 1;
    }

    // Before the sockets open: a spoke that registers finds a declared fleet
    // and a mounted /pst.
    instr::istate::HqClient::Options hq_opts;
    hq_opts.os_release = root + "/etc/os-release";
    instr::istate::HqClient hq(core, hq_opts);

    core.boot(defaults);
    // Last in the startup order, never a precondition (§7.1).
    hq.start();

    std::vector<std::unique_ptr<grpc::Service>> services;
    auto server = instr::istate::build_hub_server(core, run_dir, &services);
    if (!server)
    {
        std::fprintf(stderr, "istate: gRPC server failed to start\n");
        return 1;
    }

    instr::sd_notify_ready();

    // Liveness sweeps and the watchdog keep-alive, on the main loop.
    bool required_live = false;
    instr::run_until_stop(
        stop,
        [&] {
            auto evs = core.orchestrator().liveness_sweep(double(ts.mono_ns()) / 1e9, core.options().liveness_hang_timeout_s);
            for (const auto& ev : evs)
            {
                log.warning("istate", "liveness: " + ev.daemon + " " + ev.event);
                // Crash forensics (§7.7): capture on abnormal daemon exit. The
                // capture itself lives in logmanager; istate is what notices, so
                // it is istate that has to ask. Without this the forensic path
                // only ever fired when an operator ran the ctrl op by hand —
                // long after the evidence it exists for was gone.
                if (ev.event == "hung" || ev.event == "degraded")
                {
                    instr::JValue crash_args = instr::JValue::object();
                    crash_args.set("daemon", instr::JValue(ev.daemon));
                    // Empty coredump path: logmanager resolves it from the
                    // platform's coredump directory.
                    crash_args.set("tail_lines", instr::JValue(200));
                    instr::common::Command cmd;
                    cmd.set_op("crash-report");
                    cmd.set_json_args(crash_args.dump());
                    cmd.set_issued_by("istate");
                    // Fire and forget: a forensic capture must never hold up the
                    // liveness sweep or the keep-alive (R10).
                    (void)core.relay_command("logmanager", cmd);
                }
            }
            // systemd owns /dev/watchdog. istate only answers for the suite: no
            // keep-alive while a required daemon is down, so systemd restarts
            // istate after WatchdogSec= and finally reboots (instr-istate.service).
            const bool live = core.orchestrator().required_live();
            if (live) instr::sd_notify("WATCHDOG=1");
            if (live != required_live)
            {
                required_live = live;
                if (live) { log.info("istate", "all required daemons are up"); }
                else { log.error("istate", "a required daemon is down; watchdog keep-alive suspended"); }
            }
            core.tick_changes();
            core.budgets().record_usage("spool", core.outbox().spool().bytes());

            // §6: "an alarm raised before the limit". A log line is not an alarm —
            // nobody is watching the journal on a fielded device, and the whole
            // point of the budget is to be visible before storage wedges anything.
            // Edge-triggered so a standing condition does not re-raise every second.
            static std::set<std::string> warned, exceeded;
            auto sync = [&](const std::vector<std::string>& now, std::set<std::string>& seen, uint32_t alarm_id, const char* what) {
                std::set<std::string> current(now.begin(), now.end());
                for (const auto& c : current)
                {
                    if (seen.insert(c).second)
                    {
                        log.warning("istate", std::string("storage budget ") + what + ": " + c);
                        core.raise_alarm(alarm_id, std::string("consumer '") + c + "' " + what);
                    }
                }
                for (auto it = seen.begin(); it != seen.end();)
                {
                    if (current.count(*it)) { ++it; }
                    else
                    {
                        log.info("istate", std::string("storage budget recovered: ") + *it);
                        it = seen.erase(it);
                    }
                }
                if (current.empty() && !seen.empty()) seen.clear();
                if (current.empty()) core.clear_alarm(alarm_id);
            };
            sync(core.budgets().over_warning(), warned, instr::INSTR_ALARM_ISTATE_BUDGET_WARNING, "warning");
            sync(core.budgets().over_limit(), exceeded, instr::INSTR_ALARM_ISTATE_BUDGET_EXCEEDED, "exceeded");
            return true;
        },
        1000);

    core.shutdown();
    hq.stop();
    server->Shutdown();
    ctrl.stop();
    return 0;
}