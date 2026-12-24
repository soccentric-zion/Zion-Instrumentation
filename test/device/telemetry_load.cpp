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
 * @file test/device/telemetry_load.cpp
 * @brief Feeds the telemetry daemon through its ctrl socket, for the memory check in run.sh.
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include <cstdio>
#include <cstdlib>
#include <string>

#include "instr/ctrl/ctrl.h"

/// @brief usage: telemetry_load SAMPLES SAMPLES_PER_FLUSH NAME_LENGTH [SOCKET]
int main(int argc, char** argv)
{
    if (argc < 4) return 2;
    const long samples = std::atol(argv[1]), per_flush = std::atol(argv[2]);
    const std::string pad(size_t(std::atol(argv[3])), 'm');
    instr::ctrl::CtrlClient c(argc > 4 ? argv[4] : "/run/instrumentation/telemetry-ctrl.sock");
    auto e = c.connect();
    if (!e.ok()) return std::fprintf(stderr, "%s\n", e.str().c_str()), 1;
    for (long i = 1; i <= samples; ++i)
    {
        auto r = c.call("ingest", "{\"metric\":\"" + pad + std::to_string(i % 200) + "\",\"value\":1}");
        if (r.ok && per_flush > 0 && i % per_flush == 0) r = c.call("flush", "{}");
        if (!r.ok) return std::fprintf(stderr, "%s\n", r.error_message.c_str()), 1;
    }
    return 0;
}
