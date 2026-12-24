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
 * @file lib/common/include/instr/common/daemon_skeleton.h
 * @brief standard daemon lifecycle skeleton (REQ §4)
 *
 * Signal handling, graceful shutdown, readiness notification (sd_notify),
 * argument parsing shared by every daemon main.
 *
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#pragma once
#include <atomic>
#include <functional>
#include <csignal>
#include <string>

#include "instr/common/error.h"

namespace instr
{

/// @brief Shared daemon command-line arguments.
struct DaemonArgs
{
    std::string name; ///< Daemon identity (from argv or the caller).
    std::string socket_override; ///< --socket PATH (ctrl socket override).
    std::string hub_socket; ///< --hub PATH: istate registration socket.
    ///< --root PATH: relocate /pst and /run for tests. A path prefix without a
    /// trailing slash, so root + "/run" is always well formed; "" is the real
    /// root. "/" would yield "//run", and gRPC rejects "unix://run/..." targets.
    std::string root;
    ///< --platform native|simulated (or INSTR_PLATFORM). The simulated platform
    /// must be able to run the entire suite on a build host with no hardware
    /// (REQ §5), which means the daemons themselves have to be able to select
    /// it — not only the unit tests.
    std::string platform = "native";
    bool help = false; ///< Set when --help was requested.
};

/// @brief True when the daemon was asked for the simulated platform.
/// @param a Parsed daemon arguments.
/// @return True when platform == "simulated".
inline bool use_simulated_platform(const DaemonArgs& a)
{
    return a.platform == "simulated";
}

/// @brief Parse the shared daemon arguments (@p daemon_name fills DaemonArgs::name).
/// @param argc Argc from main().
/// @param argv Argv from main().
/// @param daemon_name Identity used for the usage line.
/// @return Parsed arguments; help=true when --help was present.
DaemonArgs parse_daemon_args(int argc, char** argv, const std::string& daemon_name);

/// @brief Install SIGINT/SIGTERM handlers that set @p stop_flag (graceful shutdown).
///
/// SIGPIPE is ignored (write errors are handled via Result).
///
/// @param stop_flag Atomic set on SIGINT/SIGTERM.
void install_signal_handlers(std::atomic<bool>& stop_flag);

/// @brief systemd readiness notification via NOTIFY_SOCKET (datagram, no libsystemd dependency).
/// @param status e.g. "READY=1".
/// @return False when NOTIFY_SOCKET is unset (running unsupervised).
bool sd_notify(const std::string& status);

/// @brief Notify READY=1 when supervised.
inline bool sd_notify_ready()
{
    return sd_notify("READY=1");
}

/// @brief Block until @p stop_flag is set or @p heartbeat returns false.
///
/// The heartbeat runs every @p poll_ms and normally performs periodic work;
/// returning false ends the loop early.
///
/// @param stop_flag Atomic watched for shutdown.
/// @param heartbeat Periodic work callback.
/// @param poll_ms Sleep between heartbeat invocations.
void run_until_stop(const std::atomic<bool>& stop_flag, const std::function<bool()>& heartbeat, int poll_ms = 200);

} // namespace instr