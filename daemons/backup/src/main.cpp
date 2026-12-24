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
 * @file daemons/backup/src/main.cpp
 * @brief backup daemon main (thin shell, REQ §7.10). All /pst writes happen under
 *
 * istate's direction (R4): the commit function is wired by istate's relay.
 *
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include <sys/stat.h>

#include <cstdio>

#include "instr/common/config_sink.h"
#include "instr/common/daemon_skeleton.h"
#include "instr/common/crypto.h"
#include "instr/common/log.h"
#include "instr/common/periodic.h"
#include "instr/common/version_gen.h"
#include "instr/ctrl/ctrl.h"
#include "instr/backup/daemon.h"
#include "instr/common/filesystem.h"

/// @brief Daemon entry: parse args, wire domain/transport, serve until stopped.
int main(int argc, char** argv)
{
    auto args = instr::parse_daemon_args(argc, argv, "backup");
    if (args.help)
    {
        std::printf("backup — encrypted backups of the configuration, restore (Arches Instrumentation)\n"
                    "usage: backup [--socket PATH] [--hub PATH] [--root PATH]\n"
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
    umask(0077); // archives are this daemon's alone
    instr::backup::BackupCore core(fs, root + "/pst/backup", ts);
    auto cfg_schema = instr::load_daemon_schema(fs, root, "backup");
    if (!cfg_schema.ok()) log.warning("backup", "no JSON Schema installed: " + cfg_schema.error.str() + " — deliveries will be applied unvalidated");

    auto table = instr::backup::build_backup_table(&core);
    std::string run_dir = root + "/run/instrumentation";
    std::string ctrl_path = args.socket_override.empty() ? run_dir + "/backup-ctrl.sock" : args.socket_override;
    instr::ctrl::CtrlServer ctrl(&table, ctrl_path);
    auto e = ctrl.start();
    if (!e.ok())
    {
        std::fprintf(stderr, "backup: ctrl server failed: %s\n", e.str().c_str());
        return 1;
    }
    std::string hub = args.hub_socket.empty() ? run_dir + "/backup.sock" : args.hub_socket;
    instr::backup::BackupSpoke spoke(&core, &log, &table, instr::transport::uds_target(hub), INSTR_VERSION);
    if (cfg_schema.ok()) spoke.set_schema(*cfg_schema);
    spoke.start();

    // Scheduled backups (§7.10): looks every ten minutes whether one is due.
    instr::PeriodicWorker scheduler("backup-schedule", 600.0, [&] { core.run_schedule(); });
    scheduler.start();

    instr::sd_notify_ready();
    instr::run_until_stop(stop, {});
    scheduler.stop();
    spoke.stop();
    ctrl.stop();
    return 0;
}
