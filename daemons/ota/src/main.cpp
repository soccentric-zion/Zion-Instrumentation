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
 * @file daemons/ota/src/main.cpp
 * @brief ota daemon main (thin shell, REQ §7.9)
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include <sys/stat.h>

#include <cstdio>
#include <cstdlib>

#include "instr/common/config_sink.h"
#include "instr/common/daemon_skeleton.h"
#include "instr/common/log.h"
#include "instr/common/periodic.h"
#include "instr/common/version_gen.h"
#include "instr/ctrl/ctrl.h"
#include "instr/ota/daemon.h"
#include "instr/common/filesystem.h"

/// @brief Daemon entry: parse args, wire domain/transport, serve until stopped.
int main(int argc, char** argv)
{
    auto args = instr::parse_daemon_args(argc, argv, "ota");
    if (args.help)
    {
        std::printf("ota — client of the Zion OTA agent (Arches Instrumentation)\n"
                    "usage: ota [--socket PATH] [--hub PATH] [--root PATH]\n"
                    "       [--help]\n");
        return 0;
    }
    std::atomic<bool> stop{false};
    instr::install_signal_handlers(stop);
    instr::StderrSink sink;
    instr::SystemTimeSource ts;
    instr::Logger log(sink, ts);
    const std::string& root = args.root; // "" is the real root; see DaemonArgs::root
    instr::NativeFileSystem fs;
    umask(0077); // /pst/state/ota is this daemon's alone
    const char* agent_env = ::getenv("INSTR_OTA_AGENT_TARGET"); // tests, or a development agent
    instr::ota::AgentClient agent(agent_env ? std::string(agent_env) : instr::transport::uds_target(root + "/run/zion-ota/agent.sock"));
    instr::ota::OtaCore core(fs, agent, ts, log, root + "/pst/state/ota");
    // The daemon's JSON Schema ships in the image; the configuration itself
    // arrives from istate over the channel (R4), never read from a file here.
    auto cfg_schema = instr::load_daemon_schema(fs, root, "ota");
    if (!cfg_schema.ok()) log.warning("ota", "no JSON Schema installed: " + cfg_schema.error.str() + " — deliveries will be applied unvalidated");

    auto table = instr::ota::build_ota_table(&core);
    std::string run_dir = root + "/run/instrumentation";
    std::string ctrl_path = args.socket_override.empty() ? run_dir + "/ota-ctrl.sock" : args.socket_override;
    instr::ctrl::CtrlServer ctrl(&table, ctrl_path);
    auto e = ctrl.start();
    if (!e.ok())
    {
        std::fprintf(stderr, "ota: ctrl server failed: %s\n", e.str().c_str());
        return 1;
    }
    std::string hub = args.hub_socket.empty() ? run_dir + "/ota.sock" : args.hub_socket;
    instr::ota::OtaSpoke spoke(&core, &log, &table, instr::transport::uds_target(hub), INSTR_VERSION);
    if (cfg_schema.ok()) spoke.set_schema(*cfg_schema);
    spoke.start();

    // Notices trial, confirmed and rolled back; the agent itself decides them.
    instr::PeriodicWorker ticker("ota-tick", 10.0, [&] { core.poll(); });
    ticker.start();

    instr::sd_notify_ready();
    instr::run_until_stop(stop, {});
    core.stop(); // first: the ticker may be waiting for the agent
    ticker.stop();
    spoke.stop();
    ctrl.stop();
    return 0;
}
