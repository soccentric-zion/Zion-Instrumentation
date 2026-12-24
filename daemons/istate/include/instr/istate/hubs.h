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
 * @file daemons/istate/include/instr/istate/hubs.h
 * @brief gRPC server wiring: nine per-spoke hub services (one socket per
 *
 * daemon, mode 0660 owned instr-<daemon>:instr-istate), the Configuration API (§3.3),
 * and the application API (R5).
 *
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#pragma once
#include <grpcpp/grpcpp.h>

#include "alarms.grpc.pb.h"
#include "backup.grpc.pb.h"
#include "faults.grpc.pb.h"
#include "hardware.grpc.pb.h"
#include "istate.grpc.pb.h"
#include "logmanager.grpc.pb.h"
#include "monitord.grpc.pb.h"
#include "networkd.grpc.pb.h"
#include "ota.grpc.pb.h"
#include "telemetry.grpc.pb.h"

#include "instr/istate/core.h"
#include "instr/istate/hub_server.h"

namespace instr
{
/// @brief istate: /pst owner, spoke orchestrator and HQ northbound bridge (R4, §7.1).
namespace istate
{

/// @brief Builds and runs the full gRPC server for istate (all hub services).
///
/// Hub impls derive from the generated nested `<X>Hub::Service` classes.
/// Socket paths are /run/instrumentation/<daemon>.sock (created by istate, §3.1)
/// plus configuration.sock.
///
/// @param core istate core the hubs ingest into.
/// @param run_dir Directory holding the sockets.
/// @param services Receives the built hub services (for the server's lifetime).
/// @return The started server, or nullptr when startup failed.
std::unique_ptr<HubServer> build_hub_server(IstateCore& core, const std::string& run_dir, std::vector<std::unique_ptr<grpc::Service>>* services);

} // namespace istate
} // namespace instr